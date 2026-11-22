#include <gtrader/execution_flow/confirmed_pair.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {
void wait_success(pid_t child) {
  int status{};
  assert(::waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
}

int main() {
  using namespace gtrader;
  std::string pattern = "/tmp/gtrader-cross-journal-XXXXXX";
  const char* created = ::mkdtemp(pattern.data());
  assert(created != nullptr);
  const auto directory = std::filesystem::path(created);
  const auto oms_path = directory / "oms.wal";
  const auto ingress_path = directory / "ingress.wal";
  const auto binding_path = directory / "pair-binding.wal";
  const execution::IngressStreamV1 stream{1, 90, 7, 42};

  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const crossing::PolicySnapshotV1 policy{5,{{1,10,20,7,99}}};
  const crossing::ReferencePriceV1 price{7,99,100,11,5};
  const runtime::EventEnvelopeV1 audit{90,1,99,45,1,5,6,1};
  const auto proposal = crossing::propose(buy,sell,policy,price,audit);
  assert(proposal.proposal.has_value());
  const execution_flow::AdmittedPairV1 admitted{
      *proposal.proposal,1001,1,1002,1,5001,5002};
  const execution::TradeReportV1 buy_report{
      {1,1,7,90,10,800,700,1},501,1001,1,10,4001,7,99,
      contracts::Side::Buy,30,100};
  const execution::TradeReportV1 sell_report{
      {2,1,7,90,11,800,700,1},502,1002,1,20,4001,7,99,
      contracts::Side::Sell,30,100};
  const auto buy_event = runtime::identity_of(buy_report.envelope);
  const auto sell_event = runtime::identity_of(sell_report.envelope);
  const execution_flow::PairBindingV1 binding{
      admitted,buy_event,sell_event,2};

  {
    oms::DurableReservationLedger oms(oms_path);
    assert(oms.healthy());
    assert(oms.add({1,1001,1,10,7,99,80,contracts::Side::Buy}) == oms::Status::Ok);
    assert(oms.add({1,1002,1,20,7,99,60,contracts::Side::Sell}) == oms::Status::Ok);
    assert(oms.reserve_pair(1,1,1001,1,1002,1,5001,5002,60) == oms::Status::Ok);
    execution_flow::DurablePairRecovery registration(binding_path,binding);
    assert(registration.healthy() && !registration.checkpointed());
  }

  const auto ingress_child = ::fork();
  assert(ingress_child >= 0);
  if (ingress_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    assert(ingress.healthy());
    assert(ingress.append(buy_report).ack == execution::AckLevel::BusinessApplied);
    assert(ingress.append(sell_report).ack == execution::AckLevel::BusinessApplied);
    ::_exit(0); // both facts committed; OMS has not consumed either
  }
  wait_success(ingress_child);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    assert(ingress.healthy() && ingress.ledger().size() == 2);
    assert(oms.healthy() && oms.snapshot(1,1001)->internal == 60);
    assert(oms.snapshot(1,1001)->executed == 0);
    execution_flow::DurablePairRecovery registration(binding_path);
    assert(registration.healthy() && !registration.checkpointed());
    assert(registration.binding().admitted.buy_reservation_id == 5001);
  }

  const auto oms_child = ::fork();
  assert(oms_child >= 0);
  if (oms_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    assert(execution_flow::apply_confirmed_pair(oms,ingress,admitted,
        buy_event,sell_event,2) == execution_flow::FlowStatus::Applied);
    ::_exit(0); // OMS command fsynced; caller never sees its result
  }
  wait_success(oms_child);
  const auto binding_size = std::filesystem::file_size(binding_path);
  {
    std::ofstream torn(binding_path, std::ios::binary | std::ios::app);
    torn.write("GTC", 3);
  }
  const auto checkpoint_child = ::fork();
  assert(checkpoint_child >= 0);
  if (checkpoint_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(recovery.healthy() && !recovery.checkpointed());
    assert(std::filesystem::file_size(binding_path) == binding_size);
    assert(recovery.reconcile(oms,ingress) == execution_flow::FlowStatus::Replay);
    assert(recovery.checkpointed());
    ::_exit(0); // checkpoint fsynced; no destructor
  }
  wait_success(checkpoint_child);
  for (int restart = 0; restart < 3; ++restart) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    assert(ingress.healthy() && oms.healthy());
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(recovery.healthy() && recovery.checkpointed());
    assert(recovery.reconcile(oms,ingress) == execution_flow::FlowStatus::Replay);
    assert(recovery.checkpointed());
    const auto buy_state = oms.snapshot(1,1001);
    const auto sell_state = oms.snapshot(1,1002);
    assert(buy_state->executed == 30 && buy_state->internal == 30);
    assert(sell_state->executed == 30 && sell_state->internal == 30);
  }
  auto changed = binding;
  changed.admitted.buy_reservation_id = 9999;
  execution_flow::DurablePairRecovery conflicting(binding_path,changed);
  assert(!conflicting.healthy());
  assert(conflicting.recovery_status() ==
         execution_flow::PairRecoveryStatus::BindingMismatch);
  {
    std::fstream corrupt(binding_path,
        std::ios::binary | std::ios::in | std::ios::out);
    corrupt.seekp(30);
    corrupt.put('x');
  }
  execution_flow::DurablePairRecovery rejected(binding_path);
  assert(!rejected.healthy());
  assert(rejected.recovery_status() ==
         execution_flow::PairRecoveryStatus::CorruptJournal);
  std::filesystem::remove_all(directory);
}

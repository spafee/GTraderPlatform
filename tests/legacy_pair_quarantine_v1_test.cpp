#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-legacy-pair-quarantine-XXXXXX";
  const auto* created=::mkdtemp(pattern.data());
  assert(created);
  const std::filesystem::path directory(created);
  const auto pair_path=directory/"legacy.gtb";
  const execution::TradeReportV1 buy_report{
      {1,1,7,90,10,800,700,1},501,1001,1,10,4001,7,99,
      contracts::Side::Buy,10,100};
  const execution::TradeReportV1 sell_report{
      {2,1,7,90,11,800,700,1},502,1002,1,20,4001,7,99,
      contracts::Side::Sell,10,100};
  const contracts::ExecutionIntentV1 buy{
      101,1,10,501,7,99,contracts::Side::Buy,110,20,3101};
  const contracts::ExecutionIntentV1 sell{
      102,1,20,502,7,99,contracts::Side::Sell,90,20,3102};
  const crossing::PolicySnapshotV1 policy{5,{{1,10,20,7,99}}};
  const crossing::ReferencePriceV1 price{7,99,100,11,5};
  const runtime::EventEnvelopeV1 audit{90,1,99,45,1,5,6,1};
  const auto candidate=crossing::propose(buy,sell,policy,price,audit);
  assert(candidate.proposal);
  const execution_flow::AdmittedPairV1 admitted{
      *candidate.proposal,1001,1,1002,1,5001,5002};
  const execution_flow::PairBindingV1 binding{
      admitted,runtime::identity_of(buy_report.envelope),
      runtime::identity_of(sell_report.envelope),77};
  {
    execution_flow::DurablePairRecovery legacy(pair_path,binding);
    assert(legacy.healthy() && !legacy.route_binding());
  }
  auto version_two=binding;
  version_two.command_id=78;
  const auto pair_v2_path=directory/"legacy-v2.gtb";
  {
    execution_flow::DurablePairRecovery legacy(pair_v2_path,
        execution_flow::PairBindingV2{version_two,42,43});
    assert(legacy.healthy() && legacy.scoped_binding() &&
           !legacy.route_binding());
  }
  std::ifstream original_input(pair_path,std::ios::binary);
  const std::string original((std::istreambuf_iterator<char>(original_input)),
                              std::istreambuf_iterator<char>());
  assert(!original.empty());
  const auto raced_pair_path=directory/"legacy-raced.gtb";
  const auto moved_raced_pair_path=directory/"legacy-raced-moved.gtb";
  const auto raced_inventory_path=directory/"legacy-raced-pairs.lpq";
  std::filesystem::copy_file(pair_path,raced_pair_path);
  bool replaced_after_inventory_sync{};
  {
    execution_flow::LegacyPairQuarantineV1 raced_inventory(
        raced_inventory_path,[&] {
          std::filesystem::rename(raced_pair_path,moved_raced_pair_path);
          std::ofstream replacement(raced_pair_path,std::ios::binary);
          replacement.write(original.data(),
              static_cast<std::streamsize>(original.size()));
          replacement.close();
          replaced_after_inventory_sync=true;
        });
    assert(raced_inventory.healthy());
    assert(raced_inventory.quarantine(raced_pair_path)==
           execution_flow::LegacyPairQuarantineStatusV1::IdentityChanged);
    assert(replaced_after_inventory_sync && !raced_inventory.healthy() &&
           raced_inventory.entries().empty());
  }
  execution_flow::LegacyPairQuarantineV1 raced_recovery(raced_inventory_path);
  assert(!raced_recovery.healthy());
  const auto throwing_inventory_path=directory/"legacy-throwing-pairs.lpq";
  execution_flow::LegacyPairQuarantineV1 throwing_inventory(
      throwing_inventory_path,[] { throw std::runtime_error("injected"); });
  auto throwing_status=execution_flow::LegacyPairQuarantineStatusV1::Appended;
  bool callback_exception_escaped{};
  try {
    throwing_status=throwing_inventory.quarantine(pair_v2_path);
  } catch (...) {
    callback_exception_escaped=true;
  }
  assert(!callback_exception_escaped &&
         throwing_status==execution_flow::LegacyPairQuarantineStatusV1::IoError &&
         !throwing_inventory.healthy() && throwing_inventory.entries().empty());

  const auto inventory_path=directory/"legacy-pairs.lpq";
  {
    execution_flow::LegacyPairQuarantineV1 inventory(inventory_path);
    assert(inventory.healthy());
    const auto corrupt_path=directory/"corrupt.gtb";
    {
      std::ofstream corrupt(corrupt_path,std::ios::binary);
      corrupt.write(original.data(),static_cast<std::streamsize>(original.size()));
      corrupt.put('x');
    }
    assert(inventory.quarantine(corrupt_path)==
           execution_flow::LegacyPairQuarantineStatusV1::InvalidLegacyPair);
    assert(inventory.quarantine(pair_path)==
           execution_flow::LegacyPairQuarantineStatusV1::Appended);
    assert(inventory.entries().size()==1);
    assert(inventory.quarantine(pair_path)==
           execution_flow::LegacyPairQuarantineStatusV1::Replay);
    assert(inventory.quarantine(pair_v2_path)==
           execution_flow::LegacyPairQuarantineStatusV1::Appended);
    assert(inventory.entries().size()==2);
  }
  {
    execution_flow::LegacyPairQuarantineV1 recovered(inventory_path);
    assert(recovered.healthy() && recovered.entries().size()==2);
    assert(recovered.entries()[0].original_path==
           std::filesystem::absolute(pair_path).lexically_normal());
    assert(recovered.entries()[1].original_path==
           std::filesystem::absolute(pair_v2_path).lexically_normal());
    execution_flow::LegacyPairQuarantineV1 competing(inventory_path);
    assert(!competing.healthy());
  }
  std::ifstream inventory_input(inventory_path,std::ios::binary);
  std::string inventory_bytes((std::istreambuf_iterator<char>(inventory_input)),
                               std::istreambuf_iterator<char>());
  assert(inventory_bytes.size()>16);
  inventory_bytes[12]^=1;
  const auto corrupt_inventory_path=directory/"corrupt-inventory.lpq";
  {
    std::ofstream corrupt(corrupt_inventory_path,std::ios::binary);
    corrupt.write(inventory_bytes.data(),
        static_cast<std::streamsize>(inventory_bytes.size()));
  }
  execution_flow::LegacyPairQuarantineV1 corrupt_inventory(
      corrupt_inventory_path);
  assert(!corrupt_inventory.healthy());
  std::ifstream retained_input(pair_path,std::ios::binary);
  const std::string retained((std::istreambuf_iterator<char>(retained_input)),
                              std::istreambuf_iterator<char>());
  assert(retained==original);
  const auto moved_path=directory/"legacy-preserved.gtb";
  std::filesystem::rename(pair_path,moved_path);
  {
    std::ofstream replacement(pair_path,std::ios::binary);
    replacement.write(original.data(),
        static_cast<std::streamsize>(original.size()));
  }
  execution_flow::LegacyPairQuarantineV1 mismatched(inventory_path);
  assert(!mismatched.healthy());
  std::ifstream moved_input(moved_path,std::ios::binary);
  const std::string moved((std::istreambuf_iterator<char>(moved_input)),
                           std::istreambuf_iterator<char>());
  assert(moved==original);
  std::filesystem::remove_all(directory);
}

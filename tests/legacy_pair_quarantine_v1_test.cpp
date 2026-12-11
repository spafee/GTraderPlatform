#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <cassert>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-legacy-pair-quarantine-XXXXXX";
  const auto* created=::mkdtemp(pattern.data());
  assert(created);
  const std::filesystem::path directory(created);
  const auto pair_path=directory/"legacy.gtb";
  const auto noncanonical_inventory=directory/"subdir"/".."/"invalid.lpq";
  std::filesystem::create_directory(directory/"subdir");
  {
    execution_flow::LegacyPairQuarantineV1 writer(noncanonical_inventory);
    assert(!writer.healthy());
    assert(!std::filesystem::exists(directory/"invalid.lpq"));
  }
  {
    const auto relative_inventory=std::filesystem::relative(
        directory/"relative-invalid.lpq");
    execution_flow::LegacyPairQuarantineV1 writer(relative_inventory);
    assert(!writer.healthy());
    assert(!std::filesystem::exists(directory/"relative-invalid.lpq"));
  }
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
  const auto missing_inventory_path=directory/"missing-pairs.lpq";
  {
    execution_flow::LegacyPairQuarantineReaderV1 missing_reader(
        missing_inventory_path);
    assert(!missing_reader.healthy());
    assert(!std::filesystem::exists(missing_inventory_path));
  }
  const auto empty_inventory_path=directory/"empty-pairs.lpq";
  {
    execution_flow::LegacyPairQuarantineV1 empty_writer(empty_inventory_path);
    assert(empty_writer.healthy());
  }
  {
    execution_flow::LegacyPairQuarantineReaderV1 empty_reader(
        empty_inventory_path);
    assert(empty_reader.healthy() && empty_reader.entries().empty() &&
           empty_reader.still_valid());
  }
  // A substituted FIFO must be rejected without waiting for a writer.
  const auto fifo_path=directory/"legacy-fifo.gtb";
  assert(::mkfifo(fifo_path.c_str(),0600)==0);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    ::alarm(2);
    execution_flow::LegacyPairQuarantineV1 writer(empty_inventory_path);
    const auto status=writer.quarantine(fifo_path);
    ::_exit(writer.healthy() &&
        status==execution_flow::LegacyPairQuarantineStatusV1::InvalidLegacyPair ? 0 : 1);
  }
  int fifo_status{};
  assert(::waitpid(child,&fifo_status,0)==child);
  assert(WIFEXITED(fifo_status) && WEXITSTATUS(fifo_status)==0);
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
  // Reject a symlink alias without reading or quarantining its regular target.
  const auto symlink_pair_path=directory/"legacy-link.gtb";
  std::filesystem::create_symlink(pair_path,symlink_pair_path);
  const auto symlink_inventory_path=directory/"legacy-symlink-pairs.lpq";
  {
    execution_flow::LegacyPairQuarantineV1 symlink_inventory(
        symlink_inventory_path);
    assert(symlink_inventory.healthy());
    assert(symlink_inventory.quarantine(symlink_pair_path)==
           execution_flow::LegacyPairQuarantineStatusV1::InvalidLegacyPair);
    assert(symlink_inventory.entries().empty());
  }
  {
    execution_flow::LegacyPairQuarantineReaderV1 symlink_inventory(
        symlink_inventory_path);
    assert(symlink_inventory.healthy() && symlink_inventory.entries().empty() &&
           symlink_inventory.still_valid());
  }
  std::ifstream symlink_target_input(pair_path,std::ios::binary);
  const std::string symlink_target_after(
      (std::istreambuf_iterator<char>(symlink_target_input)),
      std::istreambuf_iterator<char>());
  assert(symlink_target_after==original &&
         std::filesystem::is_symlink(symlink_pair_path));
  const auto torn_pair_path=directory/"legacy-torn-tail.gtb";
  {
    std::ofstream torn(torn_pair_path,std::ios::binary);
    torn.write(original.data(),static_cast<std::streamsize>(original.size()));
    torn.put('x');
  }
  std::ifstream torn_before_input(torn_pair_path,std::ios::binary);
  const std::string torn_before(
      (std::istreambuf_iterator<char>(torn_before_input)),
      std::istreambuf_iterator<char>());
  assert(torn_before.size()==original.size()+1);
  {
    execution_flow::DurablePairRecovery read_only(pair_path,std::nullopt,
        execution_flow::PairOpenMode::InspectExistingReadOnly);
    assert(read_only.healthy() && !read_only.checkpointed() &&
           !read_only.route_binding());
    execution_flow::DurablePairRecovery writer(pair_path,std::nullopt,
        execution_flow::PairOpenMode::RecoverExisting);
    assert(!writer.healthy() && writer.recovery_status()==
               execution_flow::PairRecoveryStatus::WriterBusy);
    std::ifstream input(pair_path,std::ios::binary);
    const std::string after((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
    assert(after==original);
  }
  {
    execution_flow::DurablePairRecovery read_only(pair_v2_path,std::nullopt,
        execution_flow::PairOpenMode::InspectExistingReadOnly);
    assert(read_only.healthy() && read_only.scoped_binding() &&
           !read_only.route_binding());
  }
  {
    execution_flow::DurablePairRecovery read_only(torn_pair_path,std::nullopt,
        execution_flow::PairOpenMode::InspectExistingReadOnly);
    assert(!read_only.healthy() &&
           read_only.recovery_status()==
               execution_flow::PairRecoveryStatus::CorruptJournal);
    std::ifstream input(torn_pair_path,std::ios::binary);
    const std::string after((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
    assert(after==torn_before);
  }
  {
    execution_flow::DurablePairRecovery read_only(pair_path,std::nullopt,
        execution_flow::PairOpenMode::InspectExistingReadOnly);
    execution::ExecutionIngressJournal unused_ingress(
        directory/"unused-ingress.wal",{1,90,7,1});
    // Inspect mode must never grant access to the mutating reconciliation path.
    oms::DurableReservationLedger unused_oms(directory/"unused-oms.wal");
    const auto status=read_only.reconcile(unused_oms,unused_ingress);
    assert(status==execution_flow::FlowStatus::CheckpointIoError);
    std::ifstream input(pair_path,std::ios::binary);
    const std::string after((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
    assert(after==original);
  }
  const auto torn_inventory_path=directory/"legacy-torn-pairs.lpq";
  {
    execution_flow::LegacyPairQuarantineV1 torn_inventory(
        torn_inventory_path);
    assert(torn_inventory.healthy());
    const auto status=torn_inventory.quarantine(torn_pair_path);
    assert(status!=execution_flow::LegacyPairQuarantineStatusV1::Appended &&
           status!=execution_flow::LegacyPairQuarantineStatusV1::Replay);
  }
  std::ifstream torn_after_input(torn_pair_path,std::ios::binary);
  const std::string torn_after(
      (std::istreambuf_iterator<char>(torn_after_input)),
      std::istreambuf_iterator<char>());
  assert(torn_after==torn_before);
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
  {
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
  }
  const auto ambiguous_append_size=std::filesystem::file_size(
      throwing_inventory_path);
  {
    // A crash after the synchronized append but before in-memory publication
    // must recover the durable blocker and make the same operation idempotent.
    execution_flow::LegacyPairQuarantineV1 recovered_after_ambiguous_append(
        throwing_inventory_path);
    assert(recovered_after_ambiguous_append.healthy() &&
           recovered_after_ambiguous_append.entries().size()==1);
    const auto& recovered_entry=
        recovered_after_ambiguous_append.entries().front();
    assert(recovered_entry.pair_version==2 &&
           recovered_entry.disposition==
               execution_flow::LegacyPairDispositionV1::NeedsReconciliation);
    assert(recovered_after_ambiguous_append.quarantine(pair_v2_path)==
           execution_flow::LegacyPairQuarantineStatusV1::Replay);
    assert(std::filesystem::file_size(throwing_inventory_path)==
           ambiguous_append_size);
  }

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
  {
    execution_flow::LegacyPairQuarantineReaderV1 reader(inventory_path);
    assert(reader.healthy() && reader.entries().size()==2);
    assert(reader.entries()[0].original_path==
           std::filesystem::absolute(pair_path).lexically_normal());
    assert(reader.entries()[0].disposition==
           execution_flow::LegacyPairDispositionV1::NeedsReconciliation);
    assert(reader.entries()[0].pair_version==1 &&
           reader.entries()[1].pair_version==2);
    const auto cut=reader.file_cut();
    struct stat inventory_stat{};
    assert(cut && ::lstat(inventory_path.c_str(),&inventory_stat)==0);
    assert(cut->device==static_cast<std::uint64_t>(inventory_stat.st_dev));
    assert(cut->inode==static_cast<std::uint64_t>(inventory_stat.st_ino));
    assert(cut->byte_size==inventory_bytes.size());
    assert(cut->crc32!=0 && reader.still_valid());
  }
  {
    execution_flow::LegacyPairQuarantineV1 writer(inventory_path);
    assert(writer.healthy());
    execution_flow::LegacyPairQuarantineReaderV1 competing_reader(
        inventory_path);
    assert(!competing_reader.healthy());
  }
  const auto writer_mutation_path=directory/"writer-mutation.lpq";
  const auto third_pair_path=directory/"legacy-third.gtb";
  std::filesystem::copy_file(inventory_path,writer_mutation_path);
  std::filesystem::copy_file(pair_v2_path,third_pair_path);
  {
    execution_flow::LegacyPairQuarantineV1 writer(writer_mutation_path);
    assert(writer.healthy() && writer.entries().size()==2);
    const auto original_size=std::filesystem::file_size(writer_mutation_path);
    const int fd=::open(writer_mutation_path.c_str(),O_WRONLY|O_CLOEXEC);
    assert(fd>=0);
    const char changed=static_cast<char>(inventory_bytes[12]^1);
    assert(::pwrite(fd,&changed,1,12)==1);
    assert(::fsync(fd)==0);
    ::close(fd);
    assert(writer.quarantine(third_pair_path)==
           execution_flow::LegacyPairQuarantineStatusV1::IoError);
    assert(!writer.healthy() && writer.entries().size()==2);
    assert(std::filesystem::file_size(writer_mutation_path)==original_size);
  }
  for (const auto& pair:{pair_v2_path,third_pair_path}) {
    const auto late_inventory=directory/(pair.stem().string()+"-late-mutation.lpq");
    std::filesystem::copy_file(inventory_path,late_inventory);
    const auto original_size=std::filesystem::file_size(late_inventory);
    bool mutated=false;
    execution_flow::LegacyPairQuarantineV1 writer(late_inventory,{},[&] {
      const int fd=::open(late_inventory.c_str(),O_WRONLY|O_CLOEXEC);
      assert(fd>=0);
      const char changed=static_cast<char>(inventory_bytes[12]^1);
      assert(::pwrite(fd,&changed,1,12)==1 && ::fsync(fd)==0);
      assert(::close(fd)==0);
      mutated=true;
    });
    assert(writer.healthy());
    assert(writer.quarantine(pair)==execution_flow::LegacyPairQuarantineStatusV1::IoError);
    assert(mutated && !writer.healthy() && writer.entries().size()==2);
    assert(std::filesystem::file_size(late_inventory)==original_size);
  }
  for (const auto& pair:{pair_v2_path,third_pair_path}) {
    const auto inventory_copy=directory/(pair.stem().string()+"-source-race.lpq");
    const auto displaced=directory/"displaced-at-decision.gtb";
    std::filesystem::copy_file(inventory_path,inventory_copy);
    const auto original_size=std::filesystem::file_size(inventory_copy);
    {
      execution_flow::LegacyPairQuarantineV1 writer(inventory_copy,{},[&] {
        std::filesystem::rename(pair,displaced);
        std::filesystem::copy_file(displaced,pair);
      });
      assert(writer.healthy());
      assert(writer.quarantine(pair)==
             execution_flow::LegacyPairQuarantineStatusV1::IdentityChanged);
      assert(writer.entries().size()==2);
      assert(std::filesystem::file_size(inventory_copy)==original_size);
    }
    assert(std::filesystem::remove(pair));
    std::filesystem::rename(displaced,pair);
    execution_flow::LegacyPairQuarantineReaderV1 restored(inventory_copy);
    assert(restored.healthy() && restored.entries().size()==2);
  }
  {
    const auto inventory_copy=directory/"retained-source-race.lpq";
    const auto displaced=directory/"displaced-retained.gtb";
    std::filesystem::copy_file(inventory_path,inventory_copy);
    const auto original_size=std::filesystem::file_size(inventory_copy);
    execution_flow::LegacyPairQuarantineV1 writer(inventory_copy,{},[&] {
      std::filesystem::rename(pair_path,displaced);
      std::filesystem::copy_file(displaced,pair_path);
    });
    assert(writer.healthy());
    assert(writer.quarantine(third_pair_path)==
           execution_flow::LegacyPairQuarantineStatusV1::IoError);
    assert(!writer.healthy() && writer.entries().size()==2);
    assert(std::filesystem::file_size(inventory_copy)==original_size);
    assert(std::filesystem::remove(pair_path));
    std::filesystem::rename(displaced,pair_path);
  }
  const auto duplicate_inventory_path=directory/"duplicate-inventory.lpq";
  {
    std::ofstream duplicate(duplicate_inventory_path,std::ios::binary);
    duplicate.write(inventory_bytes.data(),
        static_cast<std::streamsize>(inventory_bytes.size()));
    duplicate.write(inventory_bytes.data(),
        static_cast<std::streamsize>(inventory_bytes.size()));
  }
  {
    execution_flow::LegacyPairQuarantineReaderV1 duplicate_reader(
        duplicate_inventory_path);
    assert(!duplicate_reader.healthy() && duplicate_reader.entries().empty());
  }
  {
    execution_flow::LegacyPairQuarantineV1 duplicate_writer(
        duplicate_inventory_path);
    assert(!duplicate_writer.healthy() && duplicate_writer.entries().empty());
    assert(duplicate_writer.quarantine(pair_path)==
           execution_flow::LegacyPairQuarantineStatusV1::IoError);
    assert(std::filesystem::file_size(duplicate_inventory_path)==
           2*inventory_bytes.size());
  }
  const auto replacement_test_path=directory/"reader-replacement.lpq";
  const auto moved_replacement_test_path=
      directory/"reader-replacement-moved.lpq";
  std::filesystem::copy_file(inventory_path,replacement_test_path);
  {
    execution_flow::LegacyPairQuarantineReaderV1 reader(replacement_test_path);
    assert(reader.healthy());
    std::filesystem::rename(replacement_test_path,
        moved_replacement_test_path);
    std::filesystem::copy_file(inventory_path,replacement_test_path);
    assert(!reader.still_valid());
  }
  const auto mutation_test_path=directory/"reader-mutation.lpq";
  std::filesystem::copy_file(inventory_path,mutation_test_path);
  {
    execution_flow::LegacyPairQuarantineReaderV1 reader(mutation_test_path);
    assert(reader.healthy());
    const int fd=::open(mutation_test_path.c_str(),O_WRONLY|O_CLOEXEC);
    assert(fd>=0);
    const char changed=static_cast<char>(inventory_bytes[12]^1);
    assert(::pwrite(fd,&changed,1,12)==1);
    assert(::fsync(fd)==0);
    ::close(fd);
    assert(!reader.still_valid());
  }
  const auto conflicting_inventory_path=
      directory/"conflicting-inventory.lpq";
  std::string conflicting_bytes=inventory_bytes;
  conflicting_bytes[12]^=1;
  {
    std::ofstream conflicting(conflicting_inventory_path,std::ios::binary);
    conflicting.write(inventory_bytes.data(),
        static_cast<std::streamsize>(inventory_bytes.size()));
    conflicting.write(conflicting_bytes.data(),
        static_cast<std::streamsize>(conflicting_bytes.size()));
  }
  execution_flow::LegacyPairQuarantineReaderV1 conflicting_reader(
      conflicting_inventory_path);
  assert(!conflicting_reader.healthy());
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

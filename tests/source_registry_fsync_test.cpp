#include <gtrader/execution_flow/source_registry.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
std::atomic<bool> inject_failure{false};
std::atomic<int> failed_syncs{0};
std::atomic<bool> replace_wal_during_sync{false};
std::atomic<int> replaced_wals{0};
dev_t target_device{};
ino_t target_inode{};
std::string wal_to_replace;
std::string wal_backup;
std::atomic<bool> replace_after_lstat{false};
std::atomic<int> replaced_after_lstat{0};
std::string prechecked_wal;
std::string prechecked_backup;
int registry_rewrite_fd{-1};
const std::vector<char>* registry_rewrite_bytes{};
}

extern "C" int lstat(const char* path,struct stat* info) {
  using Stat=int (*)(const char*,struct stat*);
  static const Stat real_stat=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"lstat");
    Stat result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  const int result=real_stat ? real_stat(path,info) : -1;
  if (result==0 && replace_after_lstat.load() &&
      prechecked_wal==path) {
    replace_after_lstat=false;
    assert(::rename(path,prechecked_backup.c_str())==0);
    const int replacement=::open(path,O_CREAT|O_EXCL|O_RDWR,0600);
    assert(replacement>=0);
    assert(::write(replacement,"G",1)==1);
    assert(::close(replacement)==0);
    ++replaced_after_lstat;
  }
  return result;
}

extern "C" int fsync(int descriptor) {
  struct stat info{};
  if (inject_failure.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==target_device && info.st_ino==target_inode) {
    ++failed_syncs;
    errno=EIO;
    return -1;
  }
  if (replace_wal_during_sync.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==target_device && info.st_ino==target_inode) {
    replace_wal_during_sync=false;
    assert(::rename(wal_to_replace.c_str(),wal_backup.c_str())==0);
    const int replacement=::open(wal_to_replace.c_str(),
                                 O_CREAT|O_EXCL|O_RDWR,0600);
    assert(replacement>=0);
    assert(::close(replacement)==0);
    ++replaced_wals;
  }
  using Sync=int (*)(int);
  static const Sync real_sync=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  const auto result=real_sync ? real_sync(descriptor) : -1;
  if (result==0 && registry_rewrite_bytes && ::fstat(descriptor,&info)==0 &&
      info.st_dev==target_device && info.st_ino==target_inode) {
    const auto& bytes=*registry_rewrite_bytes;
    registry_rewrite_bytes=nullptr;
    assert(::pwrite(registry_rewrite_fd,bytes.data(),bytes.size(),0)==
           static_cast<ssize_t>(bytes.size()));
    assert(real_sync(registry_rewrite_fd)==0);
  }
  return result;
}

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-source-fsync-XXXXXX";
  const char* created=::mkdtemp(pattern.data());
  assert(created);
  const auto directory=fs::path(created);
  const auto wal_path=directory/"ingress.wal";
  const auto registry_path=directory/"sources.gts";
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    execution::ExecutionIngressJournal ingress(wal_path,{1,90,7,42});
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.healthy());
    struct stat info{};
    assert(::stat(registry_path.c_str(),&info)==0);
    target_device=info.st_dev; target_inode=info.st_ino;
    inject_failure=true;
    assert(!registry.register_source(ingress));
    inject_failure=false;
    assert(failed_syncs==1);
    assert(!registry.healthy());
    assert(registry.status()==execution_flow::SourceRegistryStatus::IoError);
    ::_exit(0); // full frame may survive, but registration was not ACKed
  }
  int status{};
  assert(::waitpid(child,&status,0)==child);
  assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
  {
    execution_flow::DurableIngressSourceRegistry survived(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    assert(survived.healthy() && survived.sources().size()==1);
    assert(survived.sources()[0].stream.epoch==42);
    assert(survived.sources()[0].path==wal_path);
    struct stat info{};
    assert(::stat(registry_path.c_str(),&info)==0);
    target_device=info.st_dev; target_inode=info.st_ino;
    inject_failure=true;
    assert(!survived.capture_cut());
    inject_failure=false;
    assert(failed_syncs==1);
    const auto confirmed=survived.capture_cut();
    assert(confirmed && confirmed->sources.size()==1);
    assert(survived.verify_cut(*confirmed,
        execution_flow::SourceCutMatchMode::Exact));
  }
  fs::resize_file(registry_path,0); // model loss of the unacknowledged frame
  {
    execution_flow::DurableIngressSourceRegistry lost(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    assert(!lost.healthy());
    assert(lost.status()==
           execution_flow::SourceRegistryStatus::MissingRegistry);
  }
  {
    const auto race_wal=directory/"race.wal";
    const auto race_registry=directory/"race.gts";
    execution::ExecutionIngressJournal ingress(race_wal,{1,91,8,43});
    execution_flow::DurableIngressSourceRegistry registry(race_registry);
    assert(ingress.healthy() && registry.healthy());
    struct stat info{};
    assert(::stat(race_registry.c_str(),&info)==0);
    target_device=info.st_dev; target_inode=info.st_ino;
    wal_to_replace=race_wal.string();
    wal_backup=(directory/"race-backup.wal").string();
    replace_wal_during_sync=true;
    assert(!registry.register_source(ingress));
    assert(replaced_wals==1);
    assert(!registry.healthy());
    assert(registry.status()==
           execution_flow::SourceRegistryStatus::SourceMismatch);
  }
  {
    execution_flow::DurableIngressSourceRegistry recovered(
        directory/"race.gts",
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    assert(recovered.healthy() && recovered.sources().size()==1);
    assert(!execution_flow::open_registered_sources(recovered));
    const auto observed=execution_flow::open_registered_sources_observed(
        recovered);
    assert(!observed.sources && observed.source_index==0 &&
           observed.status==
               execution_flow::RegisteredSourceOpenStatusV1::IdentityMismatch);
  }
  {
    const auto guarded_wal=directory/"guarded.wal";
    const auto guarded_registry=directory/"guarded.gts";
    execution::ExecutionIngressJournal ingress(guarded_wal,{1,92,9,44});
    execution_flow::DurableIngressSourceRegistry registry(guarded_registry);
    assert(ingress.healthy() && registry.healthy());
    assert(registry.register_source(ingress));
    assert(registry.path_identity_matches());
    assert(::rename(guarded_registry.c_str(),
                    (directory/"guarded-old.gts").c_str())==0);
    const int replacement=::open(guarded_registry.c_str(),
                                 O_CREAT|O_EXCL|O_RDWR,0600);
    assert(replacement>=0 && ::close(replacement)==0);
    assert(registry.healthy());
    assert(!registry.path_identity_matches());
    assert(!execution_flow::open_registered_sources(registry));
    const auto observed=execution_flow::open_registered_sources_observed(
        registry);
    assert(!observed.sources && !observed.source_index &&
           observed.status==
               execution_flow::RegisteredSourceOpenStatusV1::RegistryUnavailable);
  }
  {
    const auto expected_path=directory/"expected.wal";
    const auto old_path=directory/"expected-old.wal";
    {
      execution::ExecutionIngressJournal original(expected_path,{1,93,10,45});
      assert(original.healthy());
    }
    struct stat expected{};
    assert(::stat(expected_path.c_str(),&expected)==0);
    const execution::IngressFileIdentityV1 identity{
        static_cast<std::uint64_t>(expected.st_dev),
        static_cast<std::uint64_t>(expected.st_ino)};
    {
      execution::ExecutionIngressJournal matching(
          expected_path,{1,93,10,45},{},
          execution::IngressOpenMode::RecoverExisting,identity);
      assert(matching.healthy());
    }
    assert(::rename(expected_path.c_str(),old_path.c_str())==0);
    { const int replacement=::open(expected_path.c_str(),
                                   O_CREAT|O_EXCL|O_RDWR,0600);
      assert(replacement>=0);
      assert(::write(replacement,"G",1)==1);
      assert(::close(replacement)==0); }
    execution::ExecutionIngressJournal rejected(
        expected_path,{1,93,10,45},{},
        execution::IngressOpenMode::RecoverExisting,
        identity);
    assert(!rejected.healthy());
    assert(rejected.recovery_status()==
           execution::JournalRecoveryStatus::SourceMismatch);
    assert(fs::file_size(expected_path)==1);
    assert(!fs::exists(expected_path.string()+".gap"));
    assert(!fs::exists(expected_path.string()+".quarantine"));
  }
  {
    const auto prechecked_path=directory/"prechecked.wal";
    const auto prechecked_registry=directory/"prechecked.gts";
    execution_flow::DurableIngressSourceRegistry registry(prechecked_registry);
    assert(registry.healthy());
    {
      execution::ExecutionIngressJournal ingress(prechecked_path,{1,94,11,46});
      assert(ingress.healthy() && registry.register_source(ingress));
    }
    prechecked_wal=prechecked_path.string();
    prechecked_backup=(directory/"prechecked-old.wal").string();
    replace_after_lstat=true;
    assert(!execution_flow::open_registered_sources(registry));
    assert(replaced_after_lstat==1);
    const auto observed=execution_flow::open_registered_sources_observed(
        registry);
    assert(!observed.sources && observed.source_index==0 &&
           observed.status==
               execution_flow::RegisteredSourceOpenStatusV1::IdentityMismatch);
    assert(fs::file_size(prechecked_path)==1);
    assert(!fs::exists(prechecked_path.string()+".gap"));
    assert(!fs::exists(prechecked_path.string()+".quarantine"));
  }
  {
    const auto normal_wal=directory/"normal.wal";
    const auto normal_registry=directory/"normal.gts";
    execution_flow::DurableIngressSourceRegistry registry(normal_registry);
    {
      execution::ExecutionIngressJournal ingress(normal_wal,{1,95,12,47});
      assert(ingress.healthy() && registry.register_source(ingress));
    }
    {
      auto observed=execution_flow::open_registered_sources_observed(registry);
      assert(observed.status==
             execution_flow::RegisteredSourceOpenStatusV1::OpenedAllRegistered);
      assert(observed.sources && observed.sources->size()==1 &&
             !observed.source_index);
      const auto busy=execution_flow::open_registered_sources_observed(registry);
      assert(!busy.sources && busy.source_index==0 &&
             busy.status==
                 execution_flow::RegisteredSourceOpenStatusV1::WriterBusy);
    }
    assert(fs::remove(normal_wal));
    const auto missing=execution_flow::open_registered_sources_observed(registry);
    assert(!missing.sources && missing.source_index==0 &&
           missing.status==
               execution_flow::RegisteredSourceOpenStatusV1::MissingSource);
    assert(!execution_flow::open_registered_sources(registry));
  }
  {
    const auto corrupt_wal=directory/"corrupt.wal";
    const auto corrupt_registry=directory/"corrupt.gts";
    execution_flow::DurableIngressSourceRegistry registry(corrupt_registry);
    {
      execution::ExecutionIngressJournal ingress(corrupt_wal,{1,96,13,48});
      assert(ingress.healthy() && registry.register_source(ingress));
      const execution::TradeReportV1 fill{
          {700,1,13,96,1,100,70,1},500,901,1,10,4001,7,99,
          contracts::Side::Buy,1,100};
      assert(ingress.append(fill).ack==execution::AckLevel::BusinessApplied);
    }
    const int descriptor=::open(corrupt_wal.c_str(),O_RDWR);
    assert(descriptor>=0);
    char changed{};
    assert(::pread(descriptor,&changed,1,20)==1);
    changed^=1;
    assert(::pwrite(descriptor,&changed,1,20)==1);
    assert(::fsync(descriptor)==0);
    assert(::close(descriptor)==0);
    const auto observed=execution_flow::open_registered_sources_observed(
        registry);
    assert(!observed.sources && observed.source_index==0 &&
           observed.status==
               execution_flow::RegisteredSourceOpenStatusV1::CorruptJournal);
    assert(!execution_flow::open_registered_sources(registry));
  }
  {
    const auto first_path=directory/"first-observed.wal";
    execution_flow::DurableIngressSourceRegistry registry(
        directory/"observed-sources.gts");
    const execution::TradeReportV1 first_fill{
        {800,1,13,97,1,100,70,1},501,901,1,10,4001,7,99,
        contracts::Side::Buy,1,100};
    auto second_fill=first_fill;
    second_fill.envelope.producer_id=98;
    second_fill.execution_id=502;
    {
      execution::ExecutionIngressJournal first(first_path,{1,97,13,49});
      execution::ExecutionIngressJournal second(
          directory/"second-observed.wal",{1,98,13,50});
      assert(registry.register_source(first) && registry.register_source(second));
      assert(first.append(first_fill).ack==execution::AckLevel::BusinessApplied);
      assert(second.append(second_fill).ack==execution::AckLevel::BusinessApplied);
    }

    const int fd=::open(first_path.c_str(),O_RDWR);
    assert(fd>=0);
    char original{};
    assert(::pread(fd,&original,1,20)==1);
    const char changed=original^1;
    bool changed_first=false;
    const auto observed=execution_flow::open_registered_sources_observed(
        registry,{},[&](const execution::TradeReportV1& report) {
          if (report.execution_id==second_fill.execution_id) {
            assert(::pwrite(fd,&changed,1,20)==1 && ::fsync(fd)==0);
            changed_first=true;
          }
          return true;
        });
    assert(changed_first);
    assert(!observed.sources && observed.source_index==0 &&
           observed.status==execution_flow::RegisteredSourceOpenStatusV1::IoError);
    assert(::pwrite(fd,&original,1,20)==1 && ::fsync(fd)==0 && ::close(fd)==0);
    {
      const auto reopened=execution_flow::open_registered_sources_observed(registry);
      assert(reopened.sources && reopened.sources->size()==2);
    }

    // A complete, valid replacement frame can have the same full-frame CRC
    // residue as the original. The preceding parsed fact must still be pinned.
    const auto replacement_path=directory/"valid-replacement.wal";
    auto followup=first_fill;
    followup.envelope.event_id=801;
    followup.envelope.producer_sequence=2;
    followup.execution_id=503;
    {
      execution::ExecutionIngressJournal first(first_path,{1,97,13,49});
      assert(first.append(followup).ack==execution::AckLevel::BusinessApplied);
      execution::ExecutionIngressJournal replacement(replacement_path,{1,97,13,49});
      auto repriced=first_fill;
      ++repriced.price_ticks;
      assert(replacement.append(repriced).ack==execution::AckLevel::BusinessApplied);
    }
    std::vector<char> saved_frame(fs::file_size(replacement_path));
    std::vector<char> replacement_frame(saved_frame.size());
    const int replacement=::open(replacement_path.c_str(),O_RDONLY);
    const int first=::open(first_path.c_str(),O_RDWR);
    assert(replacement>=0 && first>=0);
    const auto frame_size=static_cast<ssize_t>(saved_frame.size());
    assert(::pread(first,saved_frame.data(),saved_frame.size(),0)==frame_size);
    assert(::pread(replacement,replacement_frame.data(),replacement_frame.size(),0)==frame_size);
    assert(::close(replacement)==0 && saved_frame!=replacement_frame);
    for (const auto trigger:{followup.execution_id,second_fill.execution_id}) {
      bool rewrote_parsed_frame=false;
      const auto rewritten=execution_flow::open_registered_sources_observed(
          registry,{},[&](const execution::TradeReportV1& report) {
            if (report.execution_id==trigger) {
              assert(::pwrite(first,replacement_frame.data(),
                              replacement_frame.size(),0)==frame_size);
              assert(::fsync(first)==0);
              rewrote_parsed_frame=true;
            }
            return true;
          });
      assert(rewrote_parsed_frame);
      assert(!rewritten.sources && rewritten.source_index==0 &&
             rewritten.status==execution_flow::RegisteredSourceOpenStatusV1::IoError);
      assert(::pwrite(first,saved_frame.data(),saved_frame.size(),0)==frame_size);
      assert(::fsync(first)==0);
    }
    assert(::close(first)==0);

    {
      std::fstream file(first_path,std::ios::binary|std::ios::in|std::ios::out);
      assert(file);
      execution::ExecutionIngressJournal direct(first_path,{1,97,13,49},{},
          execution::IngressOpenMode::RecoverExisting,{},
          [&](const execution::TradeReportV1& report) {
            if (report.execution_id==followup.execution_id) {
              file.write(replacement_frame.data(),frame_size);
              file.flush();
              assert(file);
            }
            return true;
          });
      assert(!direct.healthy() && direct.ledger().snapshot().empty());
      file.seekp(0);
      file.write(saved_frame.data(),frame_size);
      file.flush();
      assert(file);
    }

    bool added_source=false;
    const auto expanded=execution_flow::open_registered_sources_observed(
        registry,{},[&](const execution::TradeReportV1& report) {
          if (report.execution_id==second_fill.execution_id) {
            execution::ExecutionIngressJournal third(
                directory/"third-observed.wal",{1,99,13,51});
            assert(registry.register_source(third));
            added_source=true;
          }
          return true;
        });
    assert(added_source);
    assert(!expanded.sources &&
           expanded.status==execution_flow::RegisteredSourceOpenStatusV1::
                                RegistryUnavailable);
    const auto reopened=execution_flow::open_registered_sources_observed(registry);
    assert(reopened.sources && reopened.sources->size()==3);
  }
  {
    using OpenStatus=execution_flow::RegisteredSourceOpenStatusV1;
    const auto path=directory/"registry-content.gts";
    const auto alternate_path=directory/"alternate-content.gts";
    const auto wal=directory/"registry-content.wal";
    execution_flow::DurableIngressSourceRegistry registry(path);
    {
      execution_flow::DurableIngressSourceRegistry alternate(alternate_path);
      execution::ExecutionIngressJournal source(wal,{1,100,13,53});
      assert(alternate.register_source(source));
    }
    {
      execution::ExecutionIngressJournal source(wal,{1,100,13,52});
      assert(registry.register_source(source));
      const execution::TradeReportV1 fill{
          {900,1,13,100,1,100,70,1},501,901,1,10,4001,7,99,
          contracts::Side::Buy,1,100};
      assert(source.append(fill).ack==execution::AckLevel::BusinessApplied);
    }
    const auto read=[](const fs::path& input) {
      std::ifstream file(input,std::ios::binary);
      assert(file);
      return std::vector<char>(std::istreambuf_iterator<char>(file),{});
    };
    const auto original=read(path);
    const auto replacement=read(alternate_path);
    assert(original.size()==replacement.size() && original!=replacement);
    const auto manifest=execution_flow::DurableSourceManifestV1::publish(
        directory/"registry-content.gtm",1,registry,{{1,100,13,52}});
    assert(manifest && manifest->matches(registry));
    const auto rewrite=[&](const std::vector<char>& bytes) {
      std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
      assert(file);
      file.write(bytes.data(),static_cast<std::streamsize>(bytes.size()));
      file.close();
      assert(file);
    };
    unsigned calls{};
    const auto changed=execution_flow::open_registered_sources_observed(
        registry,{},[&](const execution::TradeReportV1&) {
          ++calls;
          rewrite(replacement);
          return true;
        });
    assert(calls==1 && read(path)==replacement);
    assert(!changed.sources && changed.status==OpenStatus::RegistryUnavailable);
    assert(!manifest->matches(registry) &&
           !manifest->validates_registered_prefix(registry));
    const auto already_changed=execution_flow::open_registered_sources_observed(
        registry,{},[&](const execution::TradeReportV1&) {
          ++calls;
          return true;
        });
    assert(calls==1 && !already_changed.sources &&
           already_changed.status==OpenStatus::RegistryUnavailable);
    rewrite(original);
    assert(manifest->matches(registry));
    {
      const auto reopened=execution_flow::open_registered_sources_observed(registry);
      assert(reopened.sources && reopened.sources->size()==1);
    }
    {
      const auto pairs=directory/"registry-proof-pairs";
      assert(fs::create_directory(pairs));
      oms::DurableReservationLedger oms(directory/"registry-proof.omj");
      unsigned admissions{};
      const auto scan=execution_flow::reconcile_registered_pair_directory(
          pairs,oms,registry,{},[&](const execution::TradeReportV1&) {
            if (++admissions==2) rewrite(replacement);
            return true;
          });
      assert(admissions==2 && !scan.scanned);
      rewrite(original);
      assert(execution_flow::reconcile_registered_pair_directory(
          pairs,oms,registry).scanned);
    }
    rewrite(replacement);
    {
      execution::ExecutionIngressJournal source(wal,{1,100,13,52});
      assert(!registry.register_source(source));
      assert(read(path)==replacement);
    }
    rewrite(original);
    {
      execution_flow::DurableIngressSourceRegistry recovered(
          path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
      assert(recovered.healthy());
      execution::ExecutionIngressJournal successor(
          directory/"registry-next.wal",{1,100,13,54});
      struct stat info{};
      registry_rewrite_fd=::open(path.c_str(),O_RDWR);
      assert(registry_rewrite_fd>=0 && ::fstat(registry_rewrite_fd,&info)==0);
      target_device=info.st_dev;
      target_inode=info.st_ino;
      registry_rewrite_bytes=&replacement;
      assert(!recovered.register_source(successor));
      assert(!registry_rewrite_bytes && ::close(registry_rewrite_fd)==0);
      registry_rewrite_fd=-1;
      assert(!recovered.healthy() && recovered.sources().size()==1);
      const auto disk=read(path);
      assert(disk.size()>replacement.size() &&
             std::equal(replacement.begin(),replacement.end(),disk.begin()));
    }
  }
  fs::remove_all(directory);
}

#include <gtrader/execution_flow/source_manifest.hpp>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::atomic<bool> replace_during_manifest_sync{false};
std::atomic<int> replacements{0};
std::atomic<bool> fail_during_manifest_sync{false};
std::atomic<int> failed_syncs{0};
std::atomic<bool> register_during_manifest_sync{false};
std::atomic<int> registrations_during_sync{0};
std::atomic<bool> registration_during_sync_succeeded{false};
gtrader::execution_flow::DurableIngressSourceRegistry* racing_registry{};
const gtrader::execution::ExecutionIngressJournal* racing_ingress{};
std::string manifest_name;
std::string wal_name;
std::string detached_name;
}

extern "C" int fsync(int descriptor) {
  struct stat held{},named{};
  if (replace_during_manifest_sync.load() &&
      ::fstat(descriptor,&held)==0 && S_ISREG(held.st_mode) &&
      ::lstat(manifest_name.c_str(),&named)==0 &&
      held.st_dev==named.st_dev && held.st_ino==named.st_ino) {
    replace_during_manifest_sync=false;
    assert(::rename(wal_name.c_str(),detached_name.c_str())==0);
    const int replacement=::open(wal_name.c_str(),
                                 O_CREAT|O_EXCL|O_RDWR,0600);
    assert(replacement>=0 && ::close(replacement)==0);
    ++replacements;
  }
  if (fail_during_manifest_sync.load() &&
      ::fstat(descriptor,&held)==0 && S_ISREG(held.st_mode) &&
      ::lstat(manifest_name.c_str(),&named)==0 &&
      held.st_dev==named.st_dev && held.st_ino==named.st_ino) {
    fail_during_manifest_sync=false;
    ++failed_syncs;
    errno=EIO;
    return -1;
  }
  if (register_during_manifest_sync.load() &&
      ::fstat(descriptor,&held)==0 && S_ISREG(held.st_mode) &&
      ::lstat(manifest_name.c_str(),&named)==0 &&
      held.st_dev==named.st_dev && held.st_ino==named.st_ino) {
    register_during_manifest_sync=false;
    ++registrations_during_sync;
    registration_during_sync_succeeded.store(
        racing_registry && racing_ingress &&
        racing_registry->register_source(*racing_ingress));
  }
  using Sync=int (*)(int);
  static const Sync real_sync=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  return real_sync ? real_sync(descriptor) : -1;
}

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-manifest-fsync-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto wal=dir/"source.wal";
  const auto detached=dir/"detached.wal";
  const auto manifest_path=dir/"sources.gtm";
  const execution::IngressStreamV1 stream{1,94,11,47};
  execution_flow::DurableIngressSourceRegistry registry(dir/"sources.gts");
  {
    execution::ExecutionIngressJournal ingress(wal,stream);
    assert(ingress.healthy() && registry.register_source(ingress));
  }
  manifest_name=manifest_path.string();
  wal_name=wal.string();
  detached_name=detached.string();
  replace_during_manifest_sync=true;
  assert(!execution_flow::DurableSourceManifestV1::publish(
      manifest_path,1,registry,{stream}));
  assert(replacements==1 && fs::exists(manifest_path));
  const auto recovered=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(recovered && recovered->healthy());
  assert(!recovered->matches(registry));
  assert(!execution_flow::open_registered_sources(registry));
  fs::remove(wal);
  fs::rename(detached,wal);
  assert(recovered->matches(registry));
  assert(execution_flow::open_registered_sources(registry));
  {
    const auto successor_dir=dir/"successor";
    fs::create_directory(successor_dir);
    const auto first_path=successor_dir/"generation-1.gtm";
    const auto second_path=successor_dir/"generation-2.gtm";
    const auto registry_path=successor_dir/"sources.gts";
    const execution::IngressStreamV1 old_stream{1,95,12,48};
    const execution::IngressStreamV1 new_stream{1,95,12,49};
    {
      execution_flow::DurableIngressSourceRegistry sources(registry_path);
      {
        execution::ExecutionIngressJournal old_wal(
            successor_dir/"old.wal",old_stream);
        assert(old_wal.healthy() && sources.register_source(old_wal));
      }
      const auto first=execution_flow::DurableSourceManifestV1::publish(
          first_path,1,sources,{old_stream});
      assert(first && first->matches(sources));
      {
        execution::ExecutionIngressJournal new_wal(
            successor_dir/"new.wal",new_stream);
        assert(new_wal.healthy() && sources.register_source(new_wal));
      }
      manifest_name=second_path.string();
      fail_during_manifest_sync=true;
      assert(!execution_flow::DurableSourceManifestV1::publish_next(
          second_path,2,sources,{old_stream,new_stream},*first));
      assert(failed_syncs==1 && fs::exists(second_path));
    }
    execution_flow::DurableIngressSourceRegistry sources(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto first=execution_flow::DurableSourceManifestV1::recover(
        first_path);
    const auto direct=execution_flow::DurableSourceManifestV1::recover(
        second_path);
    assert(first && direct && !direct->matches(sources));
    const auto reconciled=execution_flow::DurableSourceManifestV1::
        recover_next(second_path,*first,sources);
    assert(reconciled && reconciled->matches(sources));
    assert(!execution_flow::DurableSourceManifestV1::publish_next(
        second_path,2,sources,{old_stream,new_stream},*first));
  }
  {
    const auto race_dir=dir/"registration-race";
    fs::create_directory(race_dir);
    const auto race_manifest=race_dir/"generation-1.gtm";
    const execution::IngressStreamV1 old_stream{1,96,13,50};
    const execution::IngressStreamV1 new_stream{1,96,13,51};
    execution_flow::DurableIngressSourceRegistry sources(
        race_dir/"sources.gts");
    execution::ExecutionIngressJournal old_source(
        race_dir/"old.wal",old_stream);
    execution::ExecutionIngressJournal new_source(
        race_dir/"new.wal",new_stream);
    assert(old_source.healthy() && new_source.healthy() &&
           sources.register_source(old_source));
    manifest_name=race_manifest.string();
    racing_registry=&sources;
    racing_ingress=&new_source;
    register_during_manifest_sync=true;
    const auto published=execution_flow::DurableSourceManifestV1::publish(
        race_manifest,1,sources,{old_stream});
    assert(!published && registrations_during_sync==1 &&
           registration_during_sync_succeeded &&
           sources.sources().size()==2 && fs::exists(race_manifest));
    const auto recovered=execution_flow::DurableSourceManifestV1::recover(
        race_manifest);
    assert(recovered && !recovered->matches(sources));
    racing_registry=nullptr;
    racing_ingress=nullptr;

    const auto retry_path=race_dir/"generation-1-retry.gtm";
    const auto first=execution_flow::DurableSourceManifestV1::publish(
        retry_path,1,sources,{old_stream,new_stream});
    assert(first && first->matches(sources));
    const execution::IngressStreamV1 third_stream{1,96,13,52};
    const execution::IngressStreamV1 fourth_stream{1,96,13,53};
    execution::ExecutionIngressJournal third_source(
        race_dir/"third.wal",third_stream);
    execution::ExecutionIngressJournal fourth_source(
        race_dir/"fourth.wal",fourth_stream);
    assert(third_source.healthy() && fourth_source.healthy() &&
           sources.register_source(third_source));
    const auto successor_path=race_dir/"generation-2.gtm";
    manifest_name=successor_path.string();
    racing_registry=&sources;
    racing_ingress=&fourth_source;
    registrations_during_sync=0;
    registration_during_sync_succeeded=false;
    register_during_manifest_sync=true;
    const auto successor=execution_flow::DurableSourceManifestV1::
        publish_next(successor_path,2,sources,
            {old_stream,new_stream,third_stream},*first);
    assert(!successor && registrations_during_sync==1 &&
           registration_during_sync_succeeded &&
           sources.sources().size()==4 && fs::exists(successor_path));
    const auto recovered_successor=execution_flow::
        DurableSourceManifestV1::recover(successor_path);
    assert(recovered_successor && !recovered_successor->matches(sources) &&
           !execution_flow::DurableSourceManifestV1::recover_next(
               successor_path,*first,sources));
    racing_registry=nullptr;
    racing_ingress=nullptr;
  }
  fs::remove_all(dir);
}

#include <gtrader/execution_flow/source_manifest.hpp>

#include <atomic>
#include <cassert>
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
  fs::remove_all(dir);
}

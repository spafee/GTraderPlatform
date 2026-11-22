#include <gtrader/execution_flow/source_registry.hpp>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
std::atomic<bool> inject_failure{false};
std::atomic<int> failed_syncs{0};
dev_t target_device{};
ino_t target_inode{};
}

extern "C" int fsync(int descriptor) {
  struct stat info{};
  if (inject_failure.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==target_device && info.st_ino==target_inode) {
    ++failed_syncs;
    errno=EIO;
    return -1;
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
  }
  fs::resize_file(registry_path,0); // model loss of the unacknowledged frame
  {
    execution_flow::DurableIngressSourceRegistry lost(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    assert(!lost.healthy());
    assert(lost.status()==
           execution_flow::SourceRegistryStatus::MissingRegistry);
  }
  fs::remove_all(directory);
}

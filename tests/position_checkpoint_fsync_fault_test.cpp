#include <gtrader/positions/durable_position_checkpoint_v1.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::atomic<bool> fail_sync{false};
std::atomic<bool> short_write{false};
std::atomic<int> sync_calls{0};
std::atomic<int> write_calls{0};
dev_t target_device{};
ino_t target_inode{};

bool target(int fd) {
  struct stat info{};
  return ::fstat(fd,&info)==0 && info.st_dev==target_device &&
         info.st_ino==target_inode;
}
}

extern "C" int fsync(int fd) {
  if (fail_sync.load() && target(fd)) {
    ++sync_calls;
    errno=EIO;
    return -1;
  }
  using Sync=int (*)(int);
  static const Sync real=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  return real ? real(fd) : -1;
}

extern "C" ssize_t write(int fd,const void* data,size_t count) {
  using Write=ssize_t (*)(int,const void*,size_t);
  static const Write real=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"write");
    Write result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  if (short_write.load() && target(fd)) {
    const auto call=++write_calls;
    if (call==1) return real ? real(fd,data,std::min<size_t>(count,9)) : -1;
    if (call==2) { errno=ENOSPC; return -1; }
  }
  return real ? real(fd,data,count) : -1;
}

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader::positions;
  std::string pattern="/tmp/gtrader-position-fsync-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  PositionSnapshotTokenV2 token;
  token.manifest_generation=1;
  token.manifest_device=2; token.manifest_inode=3;
  token.oms_device=4; token.oms_inode=5; token.oms_size=100;
  token.sources.push_back({{1,10,20,30},6,7,10,10,1,0,0,0,false});
  const auto path=dir/"uncertain.gpc";
  std::uintmax_t confirmed_size{};
  {
    DurablePositionCheckpointV1 checkpoint(path,42);
    assert(checkpoint.healthy());
    assert(checkpoint.record_after_projection_persisted(1,token));
    confirmed_size=fs::file_size(path);
    struct stat info{};
    assert(::stat(path.c_str(),&info)==0);
    target_device=info.st_dev; target_inode=info.st_ino;
    auto advanced=token;
    advanced.oms_size=110;
    advanced.sources[0].durable_sequence=11;
    advanced.sources[0].classified_sequence=11;
    fail_sync=true;
    assert(!checkpoint.record_after_projection_persisted(1,advanced));
    fail_sync=false;
    assert(sync_calls==1);
    assert(!checkpoint.healthy());
    assert(checkpoint.current()->token.oms_size==100);
  }
  {
    DurablePositionCheckpointV1 recovered(
        path,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.current());
    // The complete unacknowledged frame may survive an uncertain fsync.
    assert(recovered.current()->token.oms_size==110);
  }
  fs::resize_file(path,confirmed_size);
  {
    DurablePositionCheckpointV1 recovered(
        path,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.current());
    assert(recovered.current()->token.oms_size==100);
  }

  const auto short_path=dir/"short.gpc";
  {
    DurablePositionCheckpointV1 checkpoint(short_path,42);
    assert(checkpoint.healthy());
    assert(checkpoint.record_after_projection_persisted(1,token));
    struct stat info{};
    assert(::stat(short_path.c_str(),&info)==0);
    target_device=info.st_dev; target_inode=info.st_ino;
    auto advanced=token;
    advanced.oms_size=120;
    short_write=true;
    assert(!checkpoint.record_after_projection_persisted(1,advanced));
    short_write=false;
    assert(write_calls==2);
    assert(!checkpoint.healthy());
    assert(checkpoint.current()->token.oms_size==100);
  }
  {
    DurablePositionCheckpointV1 recovered(
        short_path,42,PositionCheckpointOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.current());
    assert(recovered.current()->token.oms_size==100);
    assert(recovered.record_after_projection_persisted(1,token));
  }
  fs::remove_all(dir);
}

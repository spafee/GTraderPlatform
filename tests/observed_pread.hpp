#pragma once

// Include once in a single-source test executable. Observe only this thread's
// reads of one private fixture. Other threads and file descriptors pass through.
#include <cassert>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
struct ObservedRead {
  dev_t device;
  ino_t inode;
  int retouch{-1};
  off_t fail_at{-1};
  std::size_t bytes{};
  bool fired{};
  ObservedRead* next{};
  std::size_t calls{};
  std::size_t skip_hits{};
};
thread_local ObservedRead* observed_read{};
}

extern "C" ssize_t pread(int fd,void* buffer,std::size_t count,off_t offset) {
  using Read=ssize_t (*)(int,void*,std::size_t,off_t);
  static const auto read_at=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"pread");
    Read result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  assert(read_at);
  auto* probe=observed_read;
  struct stat info{};
  if (!probe || !count || ::fstat(fd,&info)!=0 ||
      info.st_dev!=probe->device || info.st_ino!=probe->inode)
    return read_at(fd,buffer,count,offset);
  ++probe->calls;
  if (!probe->fired && probe->retouch>=0) {
    const timespec stamp[2]{{0,UTIME_OMIT},{123456789,0}};
    assert(::futimens(probe->retouch,stamp)==0);
    probe->fired=true;
    if (probe->next) observed_read=probe->next;
  }
  if (probe->fail_at>=0 && offset>=0 && offset<=probe->fail_at &&
      static_cast<std::size_t>(probe->fail_at-offset)<count) {
    if (probe->skip_hits) --probe->skip_hits;
    else {
      count=static_cast<std::size_t>(probe->fail_at-offset);
      if (!count) {
        probe->fired=true;
        errno=EIO;
        return -1;
      }
    }
  }
  const auto n=read_at(fd,buffer,count,offset);
  if (n>0) probe->bytes+=static_cast<std::size_t>(n);
  return n;
}

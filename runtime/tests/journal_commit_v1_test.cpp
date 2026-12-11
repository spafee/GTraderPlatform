#include <gtrader/runtime/journal_commit_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

using namespace gtrader::runtime;

namespace {
struct FailedSync {
  int calls{};
};

int fail_sync(void* context,int) noexcept {
  auto& state=*static_cast<FailedSync*>(context);
  ++state.calls;
  errno=EIO;
  return -1;
}

struct PartialWriteThenFail {
  int calls{};
};

ssize_t partial_write_then_fail(void* context,int fd,const std::uint8_t* bytes,
    std::size_t size) noexcept {
  auto& state=*static_cast<PartialWriteThenFail*>(context);
  if (state.calls++==0) return ::write(fd,bytes,size ? 1 : 0);
  errno=EIO;
  return -1;
}

int count_sync(void* context,int fd) noexcept {
  auto& calls=*static_cast<int*>(context);
  ++calls;
  return ::fsync(fd);
}

struct InterruptedWrite {
  int calls{};
};

ssize_t partial_then_interrupt(void* context,int fd,const std::uint8_t* bytes,
    std::size_t size) noexcept {
  auto& state=*static_cast<InterruptedWrite*>(context);
  if (state.calls++==0) return ::write(fd,bytes,size ? 1 : 0);
  if (state.calls==2) {
    errno=EINTR;
    return -1;
  }
  return ::write(fd,bytes,size);
}

int open_temp(char* path) {
  const int fd=::mkstemp(path);
  assert(fd>=0);
  return fd;
}
}

int main() {
  constexpr std::array<std::uint8_t,4> frame{0x47,0x54,0x57,0x31};
  char success_path[]="/tmp/gtrader-journal-commit-success-XXXXXX";
  const int success_fd=open_temp(success_path);
  int sync_calls=0;
  const JournalCommitIoV1 success_io{&sync_calls,nullptr,count_sync};
  assert(journal_commit_bytes_v1(success_fd,frame,success_io)==
         JournalCommitStatusV1::Durable);
  assert(sync_calls==1);
  std::array<std::uint8_t,4> observed{};
  assert(::pread(success_fd,observed.data(),observed.size(),0)==4);
  assert(observed==frame);
  assert(::close(success_fd)==0);
  assert(::unlink(success_path)==0);

  char retry_path[]="/tmp/gtrader-journal-commit-retry-XXXXXX";
  const int retry_fd=open_temp(retry_path);
  InterruptedWrite interrupted{};
  const JournalCommitIoV1 retry_io{&interrupted,partial_then_interrupt,nullptr};
  assert(journal_commit_bytes_v1(retry_fd,frame,retry_io)==
         JournalCommitStatusV1::Durable);
  assert(interrupted.calls==3);
  assert(::pread(retry_fd,observed.data(),observed.size(),0)==4);
  assert(observed==frame);
  assert(::close(retry_fd)==0);
  assert(::unlink(retry_path)==0);

  char unknown_path[]="/tmp/gtrader-journal-commit-unknown-XXXXXX";
  const int unknown_fd=open_temp(unknown_path);
  FailedSync failed_sync{};
  const JournalCommitIoV1 failed_sync_io{&failed_sync,nullptr,fail_sync};
  assert(journal_commit_bytes_v1(unknown_fd,frame,failed_sync_io)==
         JournalCommitStatusV1::Unknown);
  assert(failed_sync.calls==1);
  assert(::pread(unknown_fd,observed.data(),observed.size(),0)==4);
  assert(observed==frame);
  assert(::close(unknown_fd)==0);
  assert(::unlink(unknown_path)==0);

  char partial_path[]="/tmp/gtrader-journal-commit-partial-XXXXXX";
  const int partial_fd=open_temp(partial_path);
  PartialWriteThenFail partial{};
  const JournalCommitIoV1 partial_io{&partial,partial_write_then_fail,nullptr};
  assert(journal_commit_bytes_v1(partial_fd,frame,partial_io)==
         JournalCommitStatusV1::Unknown);
  assert(partial.calls==2);
  assert(::pread(partial_fd,observed.data(),observed.size(),0)==1);
  assert(observed[0]==frame[0]);
  assert(::close(partial_fd)==0);
  assert(::unlink(partial_path)==0);

  char guarded_path[]="/tmp/gtrader-journal-commit-owner-XXXXXX";
  const int guarded_fd=open_temp(guarded_path);
  int guarded_sync_calls=0;
  const JournalCommitIoV1 guarded_io{&guarded_sync_calls,nullptr,count_sync};
  {
    HotPathIoScopeV1 owner_scope;
    assert(journal_commit_bytes_v1(guarded_fd,frame,guarded_io)==
           JournalCommitStatusV1::NotAttempted);
  }
  assert(guarded_sync_calls==0);
  assert(::pread(guarded_fd,observed.data(),observed.size(),0)==0);
  assert(journal_commit_bytes_v1(-1,frame)==JournalCommitStatusV1::NotAttempted);
  assert(journal_commit_bytes_v1(guarded_fd,{})==JournalCommitStatusV1::NotAttempted);
  assert(::close(guarded_fd)==0);
  assert(::unlink(guarded_path)==0);
}

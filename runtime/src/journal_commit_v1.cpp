#include <gtrader/runtime/journal_commit_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <unistd.h>

namespace gtrader::runtime {
namespace {

ssize_t native_write(void*,int descriptor,const std::uint8_t* bytes,
    std::size_t size) noexcept {
  return ::write(descriptor,bytes,size);
}

int native_sync(void*,int descriptor) noexcept {
  return ::fsync(descriptor);
}

bool write_exact(int descriptor,std::span<const std::uint8_t> bytes,
    JournalCommitIoV1 io) noexcept {
  constexpr auto max_chunk=static_cast<std::size_t>(
      std::numeric_limits<ssize_t>::max());
  const auto write=io.write ? io.write : native_write;
  std::size_t written=0;
  while (written<bytes.size()) {
    const auto chunk=std::min(bytes.size()-written,max_chunk);
    const auto count=write(io.context,descriptor,bytes.data()+written,chunk);
    if (count<0 && errno==EINTR) continue;
    if (count<=0 || static_cast<std::size_t>(count)>chunk) {
      if (count>0) errno=EIO;
      return false;
    }
    written+=static_cast<std::size_t>(count);
  }
  return true;
}

} // namespace

JournalCommitStatusV1 journal_commit_bytes_v1(int descriptor,
    std::span<const std::uint8_t> bytes,JournalCommitIoV1 io) noexcept {
  if (HotPathIoScopeV1::active() || descriptor<0 || bytes.empty())
    return JournalCommitStatusV1::NotAttempted;
  if (!write_exact(descriptor,bytes,io)) return JournalCommitStatusV1::Unknown;
  const auto sync=io.sync ? io.sync : native_sync;
  if (sync(io.context,descriptor)!=0) return JournalCommitStatusV1::Unknown;
  return JournalCommitStatusV1::Durable;
}

} // namespace gtrader::runtime

#include <gtrader/runtime/journal_file_io_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <unistd.h>

namespace gtrader::runtime {
namespace {

template<class Transfer>
bool transfer_exact(std::size_t size,Transfer transfer) noexcept {
  constexpr auto max_chunk=static_cast<std::size_t>(
      std::numeric_limits<ssize_t>::max());
  std::size_t transferred=0;
  while (transferred<size) {
    const auto chunk=std::min(size-transferred,max_chunk);
    const auto count=transfer(transferred,chunk);
    if (count<0 && errno==EINTR) continue;
    if (count<=0) return false;
    if (static_cast<std::size_t>(count)>chunk) {
      errno=EIO;
      return false;
    }
    transferred+=static_cast<std::size_t>(count);
  }
  return true;
}

} // namespace

bool journal_read_exact_v1(int descriptor,std::uint64_t offset,
    std::uint8_t* target,std::size_t size) noexcept {
  constexpr auto max_offset=static_cast<std::uint64_t>(
      std::numeric_limits<off_t>::max());
  if (size && (offset>max_offset || size-1>max_offset-offset)) {
    errno=EOVERFLOW;
    return false;
  }
  return transfer_exact(size,[&](std::size_t at,std::size_t chunk) noexcept {
    return ::pread(descriptor,target+at,chunk,static_cast<off_t>(offset+at));
  });
}

bool journal_write_exact_v1(int descriptor,const std::uint8_t* source,
    std::size_t size) noexcept {
  return transfer_exact(size,[&](std::size_t at,std::size_t chunk) noexcept {
    return ::write(descriptor,source+at,chunk);
  });
}

} // namespace gtrader::runtime

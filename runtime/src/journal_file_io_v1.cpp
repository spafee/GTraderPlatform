#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <functional>
#include <limits>
#include <unistd.h>

namespace gtrader::runtime {
namespace {

bool valid_range(std::uint64_t offset,std::size_t size) noexcept {
  constexpr auto max_offset=static_cast<std::uint64_t>(
      std::numeric_limits<off_t>::max());
  if (size && (offset>max_offset || size-1>max_offset-offset)) {
    errno=EOVERFLOW;
    return false;
  }
  return true;
}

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
  if (!valid_range(offset,size)) return false;
  return transfer_exact(size,[&](std::size_t at,std::size_t chunk) noexcept {
    return ::pread(descriptor,target+at,chunk,static_cast<off_t>(offset+at));
  });
}

JournalCompareResultV1 journal_compare_range_v1(
    int descriptor,std::uint64_t offset,std::span<const std::uint8_t> expected,
    std::span<std::uint8_t> scratch,bool measure_comparison) noexcept {
  using Status=JournalCompareStatusV1;
  using Clock=std::chrono::steady_clock;
  if (HotPathIoScopeV1::active() || descriptor<0 || !valid_range(offset,expected.size()))
    return {};
  if (!expected.empty()) {
    const std::less<const std::uint8_t*> before;
    if (scratch.empty() ||
        (before(expected.data(),scratch.data()+scratch.size()) &&
         before(scratch.data(),expected.data()+expected.size()))) return {};
  }
  Clock::duration elapsed{};
  std::size_t at{};
  while (at<expected.size()) {
    const auto size=std::min(scratch.size(),expected.size()-at);
    if (!journal_read_exact_v1(descriptor,offset+at,scratch.data(),size))
      return {Status::Unavailable,at};
    const auto start=measure_comparison ? Clock::now() : Clock::time_point{};
    const auto* reference=expected.data()+at;
    if (std::memcmp(scratch.data(),reference,size)!=0) {
      // Locate the first disagreement only on the exceptional path.
      const auto mismatch=std::mismatch(reference,reference+size,scratch.data());
      return {Status::Different,at+static_cast<std::size_t>(mismatch.first-reference)};
    }
    if (measure_comparison) elapsed+=Clock::now()-start;
    at+=size;
  }
  return {Status::Equal,at,std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed)};
}

bool journal_write_exact_v1(int descriptor,const std::uint8_t* source,
    std::size_t size) noexcept {
  return transfer_exact(size,[&](std::size_t at,std::size_t chunk) noexcept {
    return ::write(descriptor,source+at,chunk);
  });
}

} // namespace gtrader::runtime

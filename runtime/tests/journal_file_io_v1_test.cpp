#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <span>
#include <unistd.h>

int main() {
  using namespace gtrader::runtime;

  char name[]="/tmp/gtrader-runtime-file-io-XXXXXX";
  const int fd=::mkstemp(name);
  assert(fd>=0 && ::unlink(name)==0);

  const std::array<std::uint8_t,4> original{11,22,33,44};
  assert(journal_write_exact_v1(fd,original.data(),original.size()));

  std::array<std::uint8_t,2> bytes{};
  assert(journal_read_exact_v1(fd,1,bytes.data(),bytes.size()));
  assert((bytes==std::array<std::uint8_t,2>{22,33}));
  assert(::lseek(fd,0,SEEK_CUR)==4);

  bytes={};
  assert(!journal_read_exact_v1(fd,3,bytes.data(),bytes.size()));
  assert(bytes[0]==44);

  // Compare an unaligned prefix and a range ending in a partial block.
  using Status=JournalCompareStatusV1;
  bytes={};
  const auto part=std::span(original).subspan(1);
  const auto match=journal_compare_range_v1(fd,1,part,bytes,true);
  assert(match.status==Status::Equal && match.matched_bytes==part.size() &&
         match.comparison_time.count()>=0 && bytes[0]==44 && ::lseek(fd,0,SEEK_CUR)==4);
  assert(journal_compare_range_v1(fd,0,std::span(original).first(3),bytes).status==
         Status::Equal);
  for (std::size_t i=0;i<original.size();++i) {
    auto changed=original;
    changed[i]^=1;
    bytes={};
    const auto mismatch=journal_compare_range_v1(fd,0,changed,bytes,true);
    assert(mismatch.status==Status::Different && mismatch.matched_bytes==i &&
           mismatch.comparison_time.count()==0 && bytes[0]==original[i<2 ? 0 : 2]);
  }
  // The last block is only partially available. Its unread bytes must not
  // be supplied by an earlier observation or reported as a difference.
  const std::array<std::uint8_t,4> past_end{22,33,44,55};
  const auto truncated=journal_compare_range_v1(fd,1,past_end,bytes);
  assert(truncated.status==Status::Unavailable && truncated.matched_bytes==2);
  assert(journal_compare_range_v1(fd,0,{},{}).status==Status::Equal);
  assert(journal_compare_range_v1(fd,0,original,{}).status==Status::Unavailable);
  assert(journal_compare_range_v1(-1,0,original,bytes).status==Status::Unavailable);
  // Reject even partial overlap before the first read can modify the oracle.
  std::array<std::uint8_t,6> shared{1,2,3,4,5,6};
  const auto initial=shared;
  const auto left=std::span(shared).first(4),right=std::span(shared).last(4);
  assert(journal_compare_range_v1(fd,0,left,left).status==Status::Unavailable);
  assert(journal_compare_range_v1(fd,0,left,right).status==Status::Unavailable);
  assert(journal_compare_range_v1(fd,0,right,left).status==Status::Unavailable);
  assert(shared==initial);
  assert(journal_compare_range_v1(fd,0,std::span(shared).first(4),
      std::span(shared).last(2)).status==Status::Different);
  bytes={};
  {
    HotPathIoScopeV1 mark;
    assert(journal_compare_range_v1(fd,0,original,bytes).status==Status::Unavailable);
    assert(bytes[0]==0 && bytes[1]==0);
  }

  const auto offset=static_cast<std::uint64_t>(
      std::numeric_limits<off_t>::max());
  errno=0;
  assert(journal_compare_range_v1(fd,offset-1,original,bytes).status==Status::Unavailable);
  assert(errno==EOVERFLOW && !bytes[0] && !bytes[1]);
  errno=0;
  assert(!journal_read_exact_v1(fd,offset,bytes.data(),bytes.size()));
  assert(errno==EOVERFLOW);
  assert(journal_read_exact_v1(-1,offset,nullptr,0));
  assert(journal_write_exact_v1(-1,nullptr,0));

  assert(!journal_read_exact_v1(-1,0,bytes.data(),bytes.size()));
  assert(errno==EBADF);
  assert(!journal_write_exact_v1(-1,original.data(),original.size()));
  assert(errno==EBADF);
  assert(::close(fd)==0);
}

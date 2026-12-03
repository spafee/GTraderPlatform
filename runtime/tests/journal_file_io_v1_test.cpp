#include <gtrader/runtime/journal_file_io_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <limits>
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

  const auto offset=static_cast<std::uint64_t>(
      std::numeric_limits<off_t>::max());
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

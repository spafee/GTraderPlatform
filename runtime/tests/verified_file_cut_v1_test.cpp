#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <sys/stat.h>

int main() {
  using namespace gtrader::runtime;
  char name[]="/tmp/gtrader-runtime-cut-XXXXXX";
  const int fd=::mkstemp(name);
  assert(fd>=0);
  const std::string bytes="verified-file-cut";
  assert(::write(fd,bytes.data(),bytes.size())==
         static_cast<ssize_t>(bytes.size()));
  assert(::close(fd)==0);
  const auto path=std::filesystem::path(name);
  {
    HotPathIoScopeV1 scope;
    assert(!verified_file_cut_v1(path));
  }
  assert(!verified_file_cut_v1(path.parent_path()));
  assert(!verified_file_cut_v1(path.string()+std::string(1,'\0')+"suffix"));
  const auto fifo=path.string()+"-fifo";
  assert(::mkfifo(fifo.c_str(),0600)==0);
  assert(!verified_file_cut_v1(fifo));
  assert(::unlink(fifo.c_str())==0);
  const auto full=verified_file_cut_v1(path);
  assert(full && full->length==bytes.size() && full->file_size==bytes.size() &&
         full->crc32==0x6f5dc687U);
  const auto prefix=verified_file_cut_v1(path,{bytes.size()-1,{}});
  assert(prefix && prefix->length==bytes.size()-1 &&
         prefix->file_size==bytes.size() && prefix->crc32==0xe2db1684U);
  assert(!verified_file_cut_v1(path,{bytes.size()+1,{}}));
  const auto expected=std::array<std::uint64_t,3>{full->device,full->inode,
                                                  full->file_size};
  assert(verified_file_cut_v1(path,{{},expected})==full);
  auto wrong=expected;
  ++wrong[1];
  assert(!verified_file_cut_v1(path,{{},wrong}));
  const auto link=path.string()+"-link";
  assert(::symlink(path.c_str(),link.c_str())==0);
  assert(!verified_file_cut_v1(link));
  assert(::unlink(link.c_str())==0);
  const auto parent_link=path.string()+"-parent-link";
  assert(::symlink(path.parent_path().c_str(),parent_link.c_str())==0);
  const auto through_parent_link=
      std::filesystem::path(parent_link)/path.filename();
  assert(verified_file_cut_v1(through_parent_link)==full);
  assert(::unlink(parent_link.c_str())==0);
  assert(::unlink(path.c_str())==0);
}

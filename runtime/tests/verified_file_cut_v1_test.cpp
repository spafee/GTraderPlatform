#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <fcntl.h>
#include <string>
#include <vector>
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
  // Keep an independent bitwise oracle for the shared streaming CRC.
  std::vector<std::uint8_t> binary(2*65536+17);
  for (std::size_t i=0;i<binary.size();++i)
    binary[i]=static_cast<std::uint8_t>(i*73U+i/251U);
  const int writer=::open(path.c_str(),O_WRONLY|O_TRUNC);
  assert(writer>=0);
  assert(::write(writer,binary.data(),binary.size())==static_cast<ssize_t>(binary.size()));
  assert(::close(writer)==0);
  assert(!verified_file_cut_v1(path,{0,expected}));
  const std::array<std::uint64_t,3> current{full->device,full->inode,binary.size()};
  for (const auto length:std::array<std::size_t,16>{
           0,1,7,8,8191,8192,8193,16383,16384,65535,65536,65537,
           131071,131072,131073,binary.size()}) {
    std::uint32_t crc=0xffffffffU;
    for (std::size_t i=0;i<length;++i) {
      crc^=binary[i];
      for (int bit=0;bit<8;++bit)
        crc=(crc>>1U)^((crc&1U) ? 0xedb88320U : 0U);
    }
    const auto cut=verified_file_cut_v1(path,{length,current});
    assert(cut && cut->crc32==~crc && cut->length==length &&
           cut->file_size==binary.size());
    if (length==binary.size()) assert(verified_file_cut_v1(path)==cut);
  }
  // A same-inode, same-size rewrite after a complete block changes only
  // cuts that include the modified byte, even at the very end of the file.
  for (const auto offset:{std::size_t{65536},binary.size()-1}) {
    const auto before=verified_file_cut_v1(path,{{},current});
    const auto prior=verified_file_cut_v1(path,{offset,current});
    assert(before && prior);
    const int edit=::open(path.c_str(),O_WRONLY);
    binary[offset]^=0x80;
    assert(edit>=0 && ::pwrite(edit,&binary[offset],1,offset)==1 && ::close(edit)==0);
    const auto changed=verified_file_cut_v1(path,{{},current});
    assert(changed && changed->crc32!=before->crc32);
    assert(verified_file_cut_v1(path,{offset,current})==prior);
  }
  assert(::unlink(path.c_str())==0);
}

#include <gtrader/runtime/journal_image_compare_v1.hpp>
#include <gtrader/runtime/journal_read_team_v1.hpp>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <limits>
#include <sys/wait.h>
#include <vector>

namespace {
constexpr std::size_t block=65536;
constexpr off_t base=7;
constexpr std::size_t size=18*block+3;
std::atomic<int> watched{-1};
std::atomic<int> failed_block{-1};
std::array<std::atomic<int>,19> reads{};
}

extern "C" ssize_t pread(int fd,void* data,std::size_t count,off_t offset) {
  using Read=ssize_t (*)(int,void*,std::size_t,off_t);
  static const auto read_at=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"pread");
    Read result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  assert(read_at);
  if (fd==watched.load()) {
    assert(offset>=base && (offset-base)%block==0);
    const auto i=(offset-base)/block;
    assert(i<reads.size() && count==(i==18 ? 3U : block));
    ++reads[i];
    if (static_cast<int>(i)==failed_block.load()) {
      errno=EIO;
      return -1;
    }
  }
  return read_at(fd,data,count,offset);
}

void test_borrowed_batch() {
  using Team=gtrader::runtime::JournalReadTeamV1;
  Team team;
  struct Batch {
    Team& team;
    std::array<unsigned,Team::lanes> visits{};
  } batch{team};
  const auto visit=[](void* ptr,std::size_t lane) noexcept {
    auto& b=*static_cast<Batch*>(ptr);
    assert(!b.team.available());
    assert(!b.team.run(ptr,[](void*,std::size_t) noexcept { assert(false); }));
    ++b.visits[lane];
  };
  assert(!team.run(nullptr,visit) && !team.run(&batch,nullptr));
  std::thread other([&] { assert(!team.run(&batch,visit)); });
  other.join();
  for (unsigned n=1;n<=1000;++n) {
    assert(team.available() && team.run(&batch,visit));
    for (const auto count:batch.visits) assert(count==n);
  }
}

int main() {
  test_borrowed_batch();
  using Images=gtrader::runtime::ParallelJournalImagesV1;
  char path[]="/tmp/journal-images-XXXXXX";
  const int fd=::mkstemp(path);
  assert(fd>=0 && ::unlink(path)==0);
  std::vector<std::uint8_t> contents(base+size);
  for (std::size_t i=0;i<contents.size();++i) contents[i]=(i/259+i*13)%251;
  assert(gtrader::runtime::journal_write_exact_v1(fd,contents.data(),contents.size()));
  const auto image=std::span(contents).subspan(base);
  assert(Images::matches(fd,base,image));
  {
    Images scope;
    watched=fd;
    {
      gtrader::runtime::HotPathIoScopeV1 hot;
      assert(!Images::matches(fd,base,image));
    }
    assert(!Images::matches(fd,std::numeric_limits<off_t>::max(),image));
    const auto pid=::fork();
    assert(pid>=0);
    if (!pid) ::_exit(Images::matches(fd,base,image) ? 1 : 0);
    int status{};
    assert(::waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
    for (const auto& n:reads) assert(n==0);
    {
      Images nested;
      assert(Images::matches(fd,base,image));
      for (const auto& n:reads) assert(n==1);
    }
    for (int i:{0,4,9,14,18}) {
      for (auto& n:reads) n=0;
      failed_block=i;
      assert(!Images::matches(fd,base,image) && reads[i]==1);
      failed_block=-1;
      for (auto& n:reads) n=0;
      assert(Images::matches(fd,base,image));
      for (const auto& n:reads) assert(n==1);
    }
    watched=-1;
    for (std::size_t bytes:{8*block-1,8*block,8*block+1,16*block-1,16*block,16*block+1,size}) {
      auto part=image.first(bytes);
      assert(Images::matches(fd,base,part));
      part.back()^=1;
      assert(!Images::matches(fd,base,part));
      part.back()^=1;
    }
    assert(::ftruncate(fd,base+size-1)==0 && !Images::matches(fd,base,image));
  }
  assert(::close(fd)==0);
}

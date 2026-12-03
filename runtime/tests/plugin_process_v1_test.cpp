#include <gtrader/runtime/plugin_process_v1.hpp>
#include <gtrader/runtime/plugin_sha256_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cassert>
#include <chrono>
#include <fcntl.h>
#include <unistd.h>

namespace {
std::array<std::uint8_t,32> digest(const char* path) {
  std::array<std::uint8_t,32> value{};
  const int fd=::open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(fd>=0);
  assert(gtrader::runtime::plugin_sha256_fd_v1(fd,value));
  ::close(fd);
  return value;
}
}

int main(int argc,char** argv) {
  assert(argc==6);
  using namespace gtrader::runtime;
  constexpr PluginCapabilityV1 quote{0x51554f54455f5631ULL,
      0x5349474e414c5f31ULL};
  constexpr PluginCapabilityV1 second{0x455845435f5f5631ULL,
      0x434845434b5f5f31ULL};
  const std::array<std::uint8_t,2> input{1,2};
  const auto quote_digest=digest(argv[2]);
  const auto helper_digest=digest(argv[1]);
  const auto second_digest=digest(argv[3]);
  const auto crash_digest=digest(argv[4]);
  const auto hang_digest=digest(argv[5]);
  PluginProcessV1 process;
  const auto good=process.run(argv[1],argv[2],quote,quote_digest,input,1,
      std::chrono::seconds(3));
  assert(good && good->size()==1 && (*good)[0]==3);
  const auto pinned=process.run_pinned(argv[1],argv[2],quote,helper_digest,
      quote_digest,input,1,std::chrono::seconds(3));
  assert(pinned && pinned->size()==1 && (*pinned)[0]==3);
  auto wrong_helper_digest=helper_digest;
  wrong_helper_digest[0]^=1;
  assert(!process.run_pinned(argv[1],argv[2],quote,wrong_helper_digest,
      quote_digest,input,1,std::chrono::seconds(3)));
  auto wrong_digest=quote_digest;
  wrong_digest[0]^=1;
  assert(!process.run(argv[1],argv[2],quote,wrong_digest,input,1,
      std::chrono::seconds(3)));
  assert(!process.run(argv[1],argv[3],quote,second_digest,input,1,
      std::chrono::seconds(3)));
  const auto other=process.run(argv[1],argv[3],second,second_digest,input,1,
      std::chrono::seconds(3));
  assert(other && other->size()==1 && (*other)[0]==3);
  assert(!process.run(argv[1],argv[4],quote,crash_digest,input,1,
      std::chrono::seconds(3)));
  const auto began=std::chrono::steady_clock::now();
  assert(!process.run(argv[1],argv[5],quote,hang_digest,input,1,
      std::chrono::milliseconds(200)));
  assert(std::chrono::steady_clock::now()-began<std::chrono::seconds(5));
  {
    HotPathIoScopeV1 owner_scope;
    assert(!process.run(argv[1],argv[2],quote,quote_digest,input,1,
        std::chrono::seconds(3)));
  }
  const auto recovered=process.run(argv[1],argv[2],quote,quote_digest,input,1,
      std::chrono::seconds(3));
  assert(recovered && recovered->size()==1 && (*recovered)[0]==3);
}

#include <gtrader/runtime/plugin_process_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cassert>
#include <chrono>

int main(int argc,char** argv) {
  assert(argc==6);
  using namespace gtrader::runtime;
  constexpr PluginCapabilityV1 quote{0x51554f54455f5631ULL,
      0x5349474e414c5f31ULL};
  constexpr PluginCapabilityV1 second{0x455845435f5f5631ULL,
      0x434845434b5f5f31ULL};
  const std::array<std::uint8_t,2> input{1,2};
  PluginProcessV1 process;
  const auto good=process.run(argv[1],argv[2],quote,input,1,
      std::chrono::seconds(3));
  assert(good && good->size()==1 && (*good)[0]==3);
  assert(!process.run(argv[1],argv[3],quote,input,1,
      std::chrono::seconds(3)));
  const auto other=process.run(argv[1],argv[3],second,input,1,
      std::chrono::seconds(3));
  assert(other && other->size()==1 && (*other)[0]==3);
  assert(!process.run(argv[1],argv[4],quote,input,1,
      std::chrono::seconds(3)));
  const auto began=std::chrono::steady_clock::now();
  assert(!process.run(argv[1],argv[5],quote,input,1,
      std::chrono::milliseconds(200)));
  assert(std::chrono::steady_clock::now()-began<std::chrono::seconds(5));
  {
    HotPathIoScopeV1 owner_scope;
    assert(!process.run(argv[1],argv[2],quote,input,1,
        std::chrono::seconds(3)));
  }
  const auto recovered=process.run(argv[1],argv[2],quote,input,1,
      std::chrono::seconds(3));
  assert(recovered && recovered->size()==1 && (*recovered)[0]==3);
}

#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <array>
#include <cassert>

int main() {
  using namespace gtrader::runtime;
  std::array<std::uint8_t,32> digest{};
  constexpr std::array<std::uint8_t,32> zero{};
  constexpr std::array<std::uint8_t,3> abc{'a','b','c'};
  const bool available=plugin_sha256_bytes_v1(abc,digest);
#ifdef GTRADER_EXPECT_PLUGIN_SHA256
  constexpr std::array<std::uint8_t,32> expected{
      0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,
      0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
      0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,
      0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad};
  assert(available && digest==expected);
#else
  assert(!available && digest==zero);
#endif
  assert(!plugin_sha256_bytes_v1({},digest));
  assert(digest==zero);
}

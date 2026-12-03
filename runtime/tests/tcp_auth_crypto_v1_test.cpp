#include <gtrader/runtime/detail/tcp_auth_crypto_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>

int main() {
  using namespace gtrader::runtime::detail;
  std::array<std::uint8_t,20> key{};
  key.fill(0x0b);
  constexpr std::array<std::uint8_t,8> message{
      'H','i',' ','T','h','e','r','e'};
  constexpr std::array<std::uint8_t,32> expected{
      0xb0,0x34,0x4c,0x61,0xd8,0xdb,0x38,0x53,
      0x5c,0xa8,0xaf,0xce,0xaf,0x0b,0xf1,0x2b,
      0x88,0x1d,0xc2,0x00,0xc9,0x83,0x3d,0xa7,
      0x26,0xe9,0x37,0x6c,0x2e,0x32,0xcf,0xf7};
  constexpr std::array<std::uint8_t,32> zero{};
  std::array<std::uint8_t,32> digest{};
  const bool available=tcp_auth_hmac_sha256_v1(key,message,digest);
#ifdef GTRADER_TCP_AUTH_CRYPTO_AVAILABLE
  assert(available && digest==expected);
  std::array<std::uint8_t,32> nonce{};
  assert(tcp_auth_random_v1(nonce));
  assert(std::any_of(nonce.begin(),nonce.end(),
      [](std::uint8_t byte) { return byte!=0; }));
#else
  assert(!available && digest==zero);
  std::array<std::uint8_t,32> nonce{};
  assert(!tcp_auth_random_v1(nonce));
#endif
  assert(tcp_auth_equal_v1(expected,expected));
  auto wrong=expected;
  wrong[0]^=1;
  assert(!tcp_auth_equal_v1(expected,wrong));
  tcp_auth_clear_v1(wrong.data(),wrong.size());
  assert(wrong==zero);
}

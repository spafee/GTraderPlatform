#include <gtrader/runtime/detail/tcp_auth_crypto_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
void test_tcp_preflight() {
  using gtrader::runtime::detail::tcp_auth_prepare_socket_v1;
  int unix_pair[2]{};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, unix_pair) == 0);
  assert(!tcp_auth_prepare_socket_v1(unix_pair[0]));
  ::close(unix_pair[0]);
  ::close(unix_pair[1]);

  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  const int client = ::socket(AF_INET, SOCK_STREAM, 0);
  assert(listener >= 0 && client >= 0);
  assert(!tcp_auth_prepare_socket_v1(listener));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  assert(::listen(listener, 1) == 0);
  socklen_t size = sizeof(address);
  assert(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
  assert(::connect(client, reinterpret_cast<sockaddr*>(&address), size) == 0);
  const int accepted = ::accept(listener, nullptr, nullptr);
  assert(accepted >= 0);
  assert(tcp_auth_prepare_socket_v1(client));
  assert(tcp_auth_prepare_socket_v1(accepted));
  assert((::fcntl(client, F_GETFL) & O_NONBLOCK) != 0);
  assert((::fcntl(client, F_GETFD) & FD_CLOEXEC) != 0);
  ::close(accepted);
  ::close(client);
  ::close(listener);
}
}  // namespace

int main() {
  test_tcp_preflight();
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

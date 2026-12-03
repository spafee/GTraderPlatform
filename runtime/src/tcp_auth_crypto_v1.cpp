#include <gtrader/runtime/detail/tcp_auth_crypto_v1.hpp>

#include <algorithm>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(GTRADER_TCP_AUTH_CRYPTO_AVAILABLE) && defined(__APPLE__)
#include <CommonCrypto/CommonHMAC.h>
#include <Security/SecRandom.h>
#elif defined(GTRADER_TCP_AUTH_CRYPTO_AVAILABLE) && defined(__linux__)
#include <openssl/hmac.h>
#include <sys/random.h>
#include <cerrno>
#endif

namespace gtrader::runtime::detail {

bool tcp_auth_hmac_sha256_v1(std::span<const std::uint8_t> key,
                             std::span<const std::uint8_t> data,
                             std::span<std::uint8_t, 32> output) noexcept {
  std::fill(output.begin(), output.end(), 0);
#if defined(GTRADER_TCP_AUTH_CRYPTO_AVAILABLE) && defined(__APPLE__)
  CCHmac(kCCHmacAlgSHA256, key.data(), key.size(), data.data(), data.size(),
         output.data());
  return true;
#elif defined(GTRADER_TCP_AUTH_CRYPTO_AVAILABLE) && defined(__linux__)
  if (key.size() > INT_MAX || data.size() > INT_MAX) return false;
  unsigned int size = 0;
  if (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data.data(),
           data.size(), output.data(), &size) == nullptr || size != output.size()) {
    std::fill(output.begin(), output.end(), 0);
    return false;
  }
  return true;
#else
  (void)key;
  (void)data;
  return false;
#endif
}

bool tcp_auth_random_v1(std::span<std::uint8_t> output) noexcept {
#if defined(GTRADER_TCP_AUTH_CRYPTO_AVAILABLE) && defined(__APPLE__)
  return SecRandomCopyBytes(kSecRandomDefault, output.size(), output.data()) == errSecSuccess;
#elif defined(GTRADER_TCP_AUTH_CRYPTO_AVAILABLE) && defined(__linux__)
  std::size_t offset = 0;
  while (offset < output.size()) {
    const auto count = getrandom(output.data() + offset, output.size() - offset,
                                 GRND_NONBLOCK);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    offset += static_cast<std::size_t>(count);
  }
  return true;
#else
  (void)output;
  return false;
#endif
}

bool tcp_auth_equal_v1(std::span<const std::uint8_t> left,
                       std::span<const std::uint8_t> right) noexcept {
  if (left.size() != right.size()) return false;
  std::uint8_t difference = 0;
  for (std::size_t i = 0; i < left.size(); ++i) difference |= left[i] ^ right[i];
  return difference == 0;
}

void tcp_auth_clear_v1(void* data, std::size_t size) noexcept {
  volatile auto* bytes = static_cast<volatile std::uint8_t*>(data);
  while (size-- != 0) *bytes++ = 0;
}

bool tcp_auth_prepare_socket_v1(int descriptor) noexcept {
  int type = 0;
  socklen_t type_size = sizeof(type);
  sockaddr_storage local{};
  sockaddr_storage peer{};
  socklen_t local_size = sizeof(local);
  socklen_t peer_size = sizeof(peer);
  if (descriptor < 0 ||
      ::getsockopt(descriptor, SOL_SOCKET, SO_TYPE, &type, &type_size) != 0 ||
      type != SOCK_STREAM ||
      ::getsockname(descriptor, reinterpret_cast<sockaddr*>(&local), &local_size) != 0 ||
      ::getpeername(descriptor, reinterpret_cast<sockaddr*>(&peer), &peer_size) != 0 ||
      (local.ss_family != AF_INET && local.ss_family != AF_INET6) ||
      peer.ss_family != local.ss_family) return false;
#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
  const int enabled = 1;
  if (::setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
                   sizeof(enabled)) != 0) return false;
#elif !defined(MSG_NOSIGNAL)
#error Authenticated TCP requires a per-socket or per-send SIGPIPE guard
#endif
  const int file_flags = ::fcntl(descriptor, F_GETFL);
  const int descriptor_flags = ::fcntl(descriptor, F_GETFD);
  return file_flags >= 0 && descriptor_flags >= 0 &&
         ::fcntl(descriptor, F_SETFL, file_flags | O_NONBLOCK) == 0 &&
         ::fcntl(descriptor, F_SETFD, descriptor_flags | FD_CLOEXEC) == 0;
}

}  // namespace gtrader::runtime::detail

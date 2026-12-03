#include <gtrader/runtime/detail/tcp_auth_crypto_v1.hpp>

#include <algorithm>
#include <climits>
#include <cstring>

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

}  // namespace gtrader::runtime::detail

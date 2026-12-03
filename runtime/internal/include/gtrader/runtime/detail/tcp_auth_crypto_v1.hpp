#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace gtrader::runtime::detail {

bool tcp_auth_hmac_sha256_v1(std::span<const std::uint8_t> key,
                             std::span<const std::uint8_t> data,
                             std::span<std::uint8_t, 32> output) noexcept;
bool tcp_auth_random_v1(std::span<std::uint8_t> output) noexcept;
bool tcp_auth_equal_v1(std::span<const std::uint8_t> left,
                       std::span<const std::uint8_t> right) noexcept;
void tcp_auth_clear_v1(void* data, std::size_t size) noexcept;
// Validates a connected Internet stream and prepares worker-owned I/O.
// The caller retains ownership of the descriptor on both outcomes.
bool tcp_auth_prepare_socket_v1(int descriptor) noexcept;

}  // namespace gtrader::runtime::detail

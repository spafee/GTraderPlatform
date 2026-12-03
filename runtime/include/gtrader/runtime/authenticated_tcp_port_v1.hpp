#pragma once

#include <gtrader/runtime/stream_message_port_v1.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>

namespace gtrader::runtime {

struct TcpAuthSourceV1 {
  std::uint64_t tenant_id{};
  std::uint64_t partition_key{};
  std::uint64_t producer_id{};
  std::uint64_t source_epoch{};
  std::uint32_t kind{};
  std::array<std::uint8_t, 32> key{};
};

// A worker-side authenticated connection. The descriptor is consumed on
// success and failure. No business frame is exposed by the handshake.
class TcpAuthSessionV1 {
 public:
  TcpAuthSessionV1(int descriptor,
                   const std::array<std::uint8_t, 32>& session_key) noexcept;
  ~TcpAuthSessionV1();
  TcpAuthSessionV1(const TcpAuthSessionV1&) = delete;
  TcpAuthSessionV1& operator=(const TcpAuthSessionV1&) = delete;

  StreamMessagePortV1& port() noexcept { return port_; }
  const std::array<std::uint8_t, 32>& session_key() const noexcept {
    return session_key_;
  }

 private:
  StreamMessagePortV1 port_;
  std::array<std::uint8_t, 32> session_key_;
};

[[nodiscard]] std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_client_v1(
    int connected_descriptor, const TcpAuthSourceV1& source,
    std::chrono::steady_clock::time_point deadline) noexcept;
[[nodiscard]] std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_server_v1(
    int connected_descriptor, const TcpAuthSourceV1& source,
    std::chrono::steady_clock::time_point deadline) noexcept;

}  // namespace gtrader::runtime

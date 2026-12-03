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
  ~TcpAuthSessionV1();
  TcpAuthSessionV1(const TcpAuthSessionV1&) = delete;
  TcpAuthSessionV1& operator=(const TcpAuthSessionV1&) = delete;

  StreamMessagePortV1& port() noexcept { return port_; }
  const std::array<std::uint8_t, 32>& session_key() const noexcept {
    return session_key_;
  }
  const TcpAuthSourceV1& source() const noexcept { return source_; }
  bool server_role() const noexcept { return server_role_; }

 private:
  friend std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_v1_impl(
      int, const TcpAuthSourceV1&,
      std::chrono::steady_clock::time_point, bool) noexcept;
  TcpAuthSessionV1(int descriptor,
                   const std::array<std::uint8_t, 32>& session_key,
                   const TcpAuthSourceV1& source, bool server_role) noexcept;
  StreamMessagePortV1 port_;
  std::array<std::uint8_t, 32> session_key_;
  TcpAuthSourceV1 source_;
  bool server_role_{};
};

[[nodiscard]] std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_client_v1(
    int connected_descriptor, const TcpAuthSourceV1& source,
    std::chrono::steady_clock::time_point deadline) noexcept;
[[nodiscard]] std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_server_v1(
    int connected_descriptor, const TcpAuthSourceV1& source,
    std::chrono::steady_clock::time_point deadline) noexcept;

class AuthenticatedTcpSenderV1 {
 public:
  explicit AuthenticatedTcpSenderV1(
      std::unique_ptr<TcpAuthSessionV1> session) noexcept;
  [[nodiscard]] StreamMessageStatusV1 queue_send(
      const RuntimeMessageViewV1& message) noexcept;
  [[nodiscard]] StreamMessageStatusV1 poll_send() noexcept;

 private:
  TcpAuthSourceV1 source_;
  std::unique_ptr<TcpAuthSessionV1> session_;
  std::uint64_t ordinal_{1};
  bool queued_{};
};

class AuthenticatedTcpReceiverV1 {
 public:
  explicit AuthenticatedTcpReceiverV1(
      std::unique_ptr<TcpAuthSessionV1> session) noexcept;
  [[nodiscard]] StreamMessageReceiveV1 poll_receive() noexcept;
  [[nodiscard]] bool release_received() noexcept;

 private:
  TcpAuthSourceV1 source_;
  std::unique_ptr<TcpAuthSessionV1> session_;
  std::uint64_t ordinal_{1};
  bool received_{};
  RuntimeMessageViewV1 received_message_{};
  StreamMessageStatusV1 terminal_{StreamMessageStatusV1::Closed};
};

}  // namespace gtrader::runtime

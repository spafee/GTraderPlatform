#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>

#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <gtrader/runtime/detail/tcp_auth_crypto_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <new>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

namespace gtrader::runtime {
namespace {
constexpr std::uint32_t kChallenge = 0x41544331;
constexpr std::uint32_t kResponse = 0x41545231;
constexpr std::uint32_t kFinish = 0x41544631;
using Clock = std::chrono::steady_clock;

struct OwnedFd {
  int descriptor;
  ~OwnedFd() { if (descriptor >= 0) ::close(descriptor); }
};

bool transfer(int descriptor, std::span<std::uint8_t> buffer, bool writing,
              Clock::time_point deadline) noexcept {
  std::size_t offset = 0;
  while (offset < buffer.size()) {
    if (Clock::now() >= deadline) return false;
    const auto count = writing ?
#if defined(MSG_NOSIGNAL)
        ::send(descriptor, buffer.data() + offset, buffer.size() - offset,
               MSG_NOSIGNAL) :
#else
        ::send(descriptor, buffer.data() + offset, buffer.size() - offset, 0) :
#endif
        ::recv(descriptor, buffer.data() + offset, buffer.size() - offset, 0);
    if (count > 0) {
      offset += static_cast<std::size_t>(count);
      continue;
    }
    if (count == 0) return false;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      const auto remaining = deadline - Clock::now();
      if (remaining <= Clock::duration::zero()) return false;
      const auto milliseconds = std::chrono::duration_cast<
          std::chrono::milliseconds>(remaining).count();
      const int timeout = static_cast<int>(std::min<std::int64_t>(
          milliseconds > 0 ? milliseconds : 1, INT_MAX));
      pollfd interest{descriptor, static_cast<short>(writing ? POLLOUT : POLLIN), 0};
      const int ready = ::poll(&interest, 1, timeout);
      if (ready == 0) return false;
      if (ready < 0 && errno != EINTR) return false;
      continue;
    }
    return false;
  }
  return true;
}

EventEnvelopeV1 control_envelope(const TcpAuthSourceV1& source) noexcept {
  return {1, source.tenant_id, source.partition_key, source.producer_id,
          1, 0, 0, 1};
}

bool send_control(int descriptor, const TcpAuthSourceV1& source,
                  std::uint32_t kind, std::span<const std::uint8_t> payload,
                  Clock::time_point deadline) noexcept {
  std::array<std::uint8_t, kRuntimeMessageHeaderSizeV1 + 64> bytes{};
  const auto encoded = encode_runtime_message_v1(
      {control_envelope(source), kind, payload}, bytes);
  return encoded.status == MessageWireStatusV1::Ok &&
         transfer(descriptor, std::span{bytes}.first(encoded.size), true,
                  deadline);
}

bool receive_control(int descriptor, const TcpAuthSourceV1& source,
                     std::uint32_t kind, std::span<std::uint8_t> payload,
                     Clock::time_point deadline) noexcept {
  std::array<std::uint8_t, kRuntimeMessageHeaderSizeV1 + 64> bytes{};
  if (!transfer(descriptor, std::span{bytes}.first(kRuntimeMessageHeaderSizeV1),
                false, deadline)) return false;
  const auto header = inspect_runtime_message_header_v1(
      std::span{bytes}.first(kRuntimeMessageHeaderSizeV1));
  if (header.status != MessageWireStatusV1::Ok ||
      header.size != kRuntimeMessageHeaderSizeV1 + payload.size()) return false;
  if (!transfer(descriptor, std::span{bytes}.subspan(kRuntimeMessageHeaderSizeV1,
                  payload.size()), false, deadline)) return false;
  const auto decoded = decode_runtime_message_v1(
      std::span{bytes}.first(header.size));
  if (decoded.status != MessageWireStatusV1::Ok || decoded.message.kind != kind)
    return false;
  const auto& event = decoded.message.envelope;
  if (event.event_id != 1 || event.producer_sequence != 1 ||
      event.tenant_id != source.tenant_id ||
      event.partition_key != source.partition_key ||
      event.producer_id != source.producer_id ||
      event.correlation_id != 0 || event.causation_id != 0 ||
      event.schema_version != 1) return false;
  std::copy(decoded.message.payload.begin(), decoded.message.payload.end(),
            payload.begin());
  return true;
}

bool make_mac(const TcpAuthSourceV1& source, std::string_view label,
              std::span<const std::uint8_t, 32> server_nonce,
              std::span<const std::uint8_t, 32> client_nonce,
              std::span<std::uint8_t, 32> output) noexcept {
  std::array<std::uint8_t, 128> transcript{};
  std::span<std::uint8_t> cursor{transcript};
  std::memcpy(cursor.data(), label.data(), label.size());
  cursor = cursor.subspan(label.size());
  detail::put_be(cursor, source.tenant_id);
  detail::put_be(cursor, source.partition_key);
  detail::put_be(cursor, source.producer_id);
  detail::put_be(cursor, source.source_epoch);
  detail::put_be(cursor, source.kind);
  std::copy(server_nonce.begin(), server_nonce.end(), cursor.begin());
  cursor = cursor.subspan(server_nonce.size());
  std::copy(client_nonce.begin(), client_nonce.end(), cursor.begin());
  cursor = cursor.subspan(client_nonce.size());
  const bool success = detail::tcp_auth_hmac_sha256_v1(
      source.key, std::span{transcript}.first(transcript.size() - cursor.size()),
      output);
  detail::tcp_auth_clear_v1(transcript.data(), transcript.size());
  return success;
}

}  // namespace

std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_v1_impl(
    int descriptor, const TcpAuthSourceV1& source,
    Clock::time_point deadline, bool server) noexcept {
  OwnedFd owned{descriptor};
  if (HotPathIoScopeV1::active() ||
      !detail::tcp_auth_prepare_socket_v1(descriptor) ||
      source.tenant_id == 0 || source.partition_key == 0 ||
      source.producer_id == 0 || source.source_epoch == 0 ||
      source.kind == 0 ||
      std::all_of(source.key.begin(), source.key.end(),
                  [](std::uint8_t byte) { return byte == 0; }) ||
      Clock::now() >= deadline) return nullptr;

  std::array<std::uint8_t, 32> backend_check{};
  const bool backend_available = detail::tcp_auth_hmac_sha256_v1(
      source.key, std::span<const std::uint8_t>{}, backend_check);
  detail::tcp_auth_clear_v1(backend_check.data(), backend_check.size());
  if (!backend_available) return nullptr;

  std::array<std::uint8_t, 32> ns{};
  std::array<std::uint8_t, 32> nc{};
  std::array<std::uint8_t, 64> response{};
  std::array<std::uint8_t, 32> expected{};
  std::array<std::uint8_t, 32> finish{};
  std::array<std::uint8_t, 32> session_key{};
  bool valid = false;
  if (server) {
    valid = detail::tcp_auth_random_v1(ns) &&
            send_control(descriptor, source, kChallenge, ns, deadline) &&
            receive_control(descriptor, source, kResponse, response, deadline);
    if (valid) {
      std::copy_n(response.begin(), nc.size(), nc.begin());
      valid = make_mac(source, "GTR-CLIENT-V1", ns, nc, expected) &&
              detail::tcp_auth_equal_v1(expected,
                  std::span{response}.subspan(nc.size(), expected.size())) &&
              make_mac(source, "GTR-SERVER-V1", ns, nc, finish) &&
              send_control(descriptor, source, kFinish, finish, deadline);
    }
  } else {
    valid = receive_control(descriptor, source, kChallenge, ns, deadline) &&
            detail::tcp_auth_random_v1(nc);
    if (valid) {
      std::copy(nc.begin(), nc.end(), response.begin());
      valid = make_mac(source, "GTR-CLIENT-V1", ns, nc, expected);
      if (valid) {
        std::copy(expected.begin(), expected.end(), response.begin() + nc.size());
        valid = send_control(descriptor, source, kResponse, response, deadline) &&
                receive_control(descriptor, source, kFinish, finish, deadline) &&
                make_mac(source, "GTR-SERVER-V1", ns, nc, expected) &&
                detail::tcp_auth_equal_v1(expected, finish);
      }
    }
  }
  if (valid) valid = make_mac(source, "GTR-SESSION-V1", ns, nc, session_key);
  detail::tcp_auth_clear_v1(ns.data(), ns.size());
  detail::tcp_auth_clear_v1(nc.data(), nc.size());
  detail::tcp_auth_clear_v1(response.data(), response.size());
  detail::tcp_auth_clear_v1(expected.data(), expected.size());
  detail::tcp_auth_clear_v1(finish.data(), finish.size());
  if (!valid) {
    detail::tcp_auth_clear_v1(session_key.data(), session_key.size());
    return nullptr;
  }
  auto session = std::unique_ptr<TcpAuthSessionV1>(
      new (std::nothrow) TcpAuthSessionV1(descriptor, session_key, source, server));
  detail::tcp_auth_clear_v1(session_key.data(), session_key.size());
  if (session) owned.descriptor = -1;
  return session;
}
TcpAuthSessionV1::TcpAuthSessionV1(
    int descriptor, const std::array<std::uint8_t, 32>& session_key,
    const TcpAuthSourceV1& source, bool server_role) noexcept
    : port_(descriptor), session_key_(session_key),
      source_{source.tenant_id, source.partition_key, source.producer_id,
              source.source_epoch, source.kind, {}}, server_role_(server_role) {}

TcpAuthSessionV1::~TcpAuthSessionV1() {
  detail::tcp_auth_clear_v1(session_key_.data(), session_key_.size());
}

std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_client_v1(
    int descriptor, const TcpAuthSourceV1& source,
    Clock::time_point deadline) noexcept {
  return authenticate_tcp_v1_impl(descriptor, source, deadline, false);
}

std::unique_ptr<TcpAuthSessionV1> authenticate_tcp_server_v1(
    int descriptor, const TcpAuthSourceV1& source,
    Clock::time_point deadline) noexcept {
  return authenticate_tcp_v1_impl(descriptor, source, deadline, true);
}
}  // namespace gtrader::runtime

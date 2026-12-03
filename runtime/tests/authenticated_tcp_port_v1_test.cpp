#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>
#include <gtrader/runtime/detail/tcp_auth_ordinal_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cassert>
#include <chrono>
#include <cerrno>
#include <netinet/in.h>
#include <limits>
#include <ranges>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

using namespace gtrader::runtime;
using Status = StreamMessageStatusV1;
using Clock = std::chrono::steady_clock;

namespace {
struct Pair { int client; int server; };
Pair loopback_pair() {
  const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  const int client = ::socket(AF_INET, SOCK_STREAM, 0);
  assert(listener >= 0 && client >= 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  assert(::listen(listener, 1) == 0);
  socklen_t size = sizeof(address);
  assert(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
  assert(::connect(client, reinterpret_cast<sockaddr*>(&address), size) == 0);
  const int server = ::accept(listener, nullptr, nullptr);
  assert(server >= 0);
  ::close(listener);
  return {client, server};
}

TcpAuthSourceV1 source() {
  TcpAuthSourceV1 result{3, 5, 7, 11, 0x54525031, {}};
  result.key.fill(0x75);
  return result;
}

struct Sessions {
  std::unique_ptr<TcpAuthSessionV1> client;
  std::unique_ptr<TcpAuthSessionV1> server;
  struct OwnedFd {
    int descriptor{-1};
    OwnedFd() = default;
    explicit OwnedFd(int fd) : descriptor(fd) {}
    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;
    OwnedFd(OwnedFd&& other) noexcept
        : descriptor(std::exchange(other.descriptor, -1)) {}
    OwnedFd& operator=(OwnedFd&& other) noexcept {
      if (descriptor >= 0) ::close(descriptor);
      descriptor = std::exchange(other.descriptor, -1);
      return *this;
    }
    ~OwnedFd() { if (descriptor >= 0) ::close(descriptor); }
    int release() noexcept { return std::exchange(descriptor, -1); }
  } raw_client, sniff_server;
};
Sessions authenticate(const TcpAuthSourceV1& config, bool retain_raw = false,
                      bool small_buffers = false) {
  const auto pair = loopback_pair();
  if (small_buffers) {
    const int limit = 1024;
    assert(::setsockopt(pair.client, SOL_SOCKET, SO_SNDBUF, &limit,
                        sizeof(limit)) == 0);
    assert(::setsockopt(pair.server, SOL_SOCKET, SO_RCVBUF, &limit,
                        sizeof(limit)) == 0);
  }
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  Sessions sessions;
  if (retain_raw) {
    sessions.raw_client = Sessions::OwnedFd(::dup(pair.client));
    sessions.sniff_server = Sessions::OwnedFd(::dup(pair.server));
    assert(sessions.raw_client.descriptor >= 0 &&
           sessions.sniff_server.descriptor >= 0);
  }
  std::thread worker([&] {
    sessions.server = authenticate_tcp_server_v1(pair.server, config, deadline);
  });
  sessions.client = authenticate_tcp_client_v1(pair.client, config, deadline);
  worker.join();
  assert(sessions.client && sessions.server);
  return sessions;
}

Status send_raw(StreamMessagePortV1& port,
                const RuntimeMessageViewV1& message) {
  assert(port.queue_send(message) == Status::Queued);
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  Status status = Status::Pending;
  while (status == Status::Pending || status == Status::WouldBlock) {
    assert(Clock::now() < deadline);
    status = port.poll_send();
  }
  return status;
}

Status receive_status(AuthenticatedTcpReceiverV1& receiver) {
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  Status status = Status::Pending;
  while (status == Status::Pending || status == Status::WouldBlock) {
    assert(Clock::now() < deadline);
    status = receiver.poll_receive().status;
  }
  return status;
}

}  // namespace

int main() {
  {
    std::uint64_t ordinal = std::numeric_limits<std::uint64_t>::max() - 1;
    assert(detail::advance_tcp_auth_ordinal_v1(ordinal));
    assert(ordinal == std::numeric_limits<std::uint64_t>::max());
    assert(!detail::advance_tcp_auth_ordinal_v1(ordinal));
    assert(ordinal == std::numeric_limits<std::uint64_t>::max());
  }
#ifndef GTRADER_TCP_AUTH_CRYPTO_AVAILABLE
  const auto pair = loopback_pair();
  assert(!authenticate_tcp_client_v1(pair.client, source(),
      Clock::now() + std::chrono::milliseconds(25)));
  ::close(pair.server);
  return 0;
#endif
  const auto config = source();
  auto sessions = authenticate(config);
  AuthenticatedTcpSenderV1 sender(std::move(sessions.client));
  AuthenticatedTcpReceiverV1 receiver(std::move(sessions.server));
  constexpr EventEnvelopeV1 event{13, 3, 5, 7, 9, 0, 0, 1};
  constexpr std::array<std::uint8_t, 3> payload{0, 0x80, 0xff};
  {
    const HotPathIoScopeV1 hot_path;
    assert(sender.queue_send({event, config.kind, payload}) == Status::Forbidden);
    assert(receiver.poll_receive().status == Status::Forbidden);
  }
  std::array<std::uint8_t, kRuntimeMessageMaxPayloadV1 - 39> too_large{};
  assert(sender.queue_send({event, config.kind, too_large}) == Status::InvalidFrame);
  assert(sender.queue_send({event, config.kind, payload}) == Status::Queued);
  assert(sender.queue_send({event, config.kind, payload}) == Status::Backpressure);
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  Status sent = Status::Pending;
  StreamMessageReceiveV1 received{Status::Pending, {}};
  while (sent != Status::Sent || received.status != Status::Message) {
    assert(Clock::now() < deadline);
    if (sent != Status::Sent) sent = sender.poll_send();
    if (received.status != Status::Message) received = receiver.poll_receive();
  }
  assert(received.message.envelope.event_id == event.event_id);
  assert(received.message.kind == config.kind);
  assert(std::ranges::equal(received.message.payload, payload));
  assert(receiver.poll_receive().message.payload.data() ==
         received.message.payload.data());
  assert(receiver.release_received());
  assert(!receiver.release_received());

  constexpr std::array<std::uint8_t, 2> second_payload{0x44, 0x55};
  assert(sender.queue_send({{14, 3, 5, 7, 10, 0, 0, 1},
                            config.kind, second_payload}) == Status::Queued);
  while ((sent = sender.poll_send()) != Status::Sent) {
    assert(Clock::now() < deadline);
    assert(sent == Status::Pending || sent == Status::WouldBlock);
  }
  assert(receive_status(receiver) == Status::Message);
  assert(std::ranges::equal(receiver.poll_receive().message.payload,
                            second_payload));
  assert(receiver.release_received());

  {
    auto tampered = authenticate(config, true);
    StreamMessagePortV1 raw(tampered.raw_client.release());
    AuthenticatedTcpReceiverV1 checked(std::move(tampered.server));
    std::array<std::uint8_t, 41> forged{};
    forged[0] = 0x7f;
    forged[8] = 1;
    assert(send_raw(raw,
                    {event, config.kind, forged}) == Status::Sent);
    assert(receive_status(checked) == Status::InvalidFrame);
    assert(checked.poll_receive().status == Status::InvalidFrame);
  }
  {
    auto wrong_source = authenticate(config, true);
    StreamMessagePortV1 raw(wrong_source.raw_client.release());
    AuthenticatedTcpReceiverV1 checked(std::move(wrong_source.server));
    std::array<std::uint8_t, 40> forged{};
    assert(send_raw(raw,
                    {{13, 3, 5, 99, 9, 0, 0, 1},
                     config.kind, forged}) == Status::Sent);
    assert(receive_status(checked) == Status::WrongSource);
  }
  {
    auto replay = authenticate(config, true);
    StreamMessagePortV1 raw(replay.raw_client.release());
    constexpr std::array<std::uint8_t, 1> one{0x45};
    const RuntimeMessageViewV1 original{event, config.kind, one};
    AuthenticatedTcpSenderV1 trusted(std::move(replay.client));
    AuthenticatedTcpReceiverV1 checked(std::move(replay.server));
    assert(trusted.queue_send(original) == Status::Queued);
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    Status status = Status::Pending;
    while (status != Status::Sent) {
      assert(Clock::now() < deadline);
      status = trusted.poll_send();
      assert(status == Status::Sent || status == Status::Pending ||
             status == Status::WouldBlock);
    }
    std::array<std::uint8_t, kRuntimeMessageHeaderSizeV1 + 41> captured{};
    while (true) {
      assert(Clock::now() < deadline);
      const auto count = ::recv(replay.sniff_server.descriptor, captured.data(),
                                captured.size(), MSG_PEEK);
      if (count == static_cast<ssize_t>(captured.size())) break;
      assert(count >= 0 || errno == EAGAIN || errno == EWOULDBLOCK ||
             errno == EINTR);
      std::this_thread::yield();
    }
    const auto decoded = decode_runtime_message_v1(captured);
    assert(decoded.status == MessageWireStatusV1::Ok &&
           decoded.message.payload.size() == 41);
    std::array<std::uint8_t, 41> duplicate{};
    std::copy(decoded.message.payload.begin(), decoded.message.payload.end(),
              duplicate.begin());
    assert(receive_status(checked) == Status::Message);
    assert(checked.release_received());
    assert(send_raw(raw, {event, config.kind, duplicate}) == Status::Sent);
    assert(receive_status(checked) == Status::InvalidFrame);
  }
  {
    auto roles = authenticate(config);
    AuthenticatedTcpSenderV1 wrong_sender(std::move(roles.server));
    AuthenticatedTcpReceiverV1 wrong_receiver(std::move(roles.client));
    assert(wrong_sender.queue_send({event, config.kind, payload}) == Status::Closed);
    assert(wrong_receiver.poll_receive().status == Status::Closed);
  }
  {
    auto bounded = authenticate(config, false, true);
    AuthenticatedTcpSenderV1 large_sender(std::move(bounded.client));
    AuthenticatedTcpReceiverV1 large_receiver(std::move(bounded.server));
    std::array<std::uint8_t, kRuntimeMessageMaxPayloadV1 - 40> maximum{};
    maximum.fill(0xa5);
    assert(large_sender.queue_send({event, config.kind, maximum}) == Status::Queued);
    assert(large_sender.queue_send({event, config.kind, payload}) ==
           Status::Backpressure);
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    Status sent = Status::Pending;
    StreamMessageReceiveV1 received{Status::Pending, {}};
    bool saw_partial = false;
    while (sent != Status::Sent || received.status != Status::Message) {
      assert(Clock::now() < deadline);
      if (sent != Status::Sent) {
        sent = large_sender.poll_send();
        saw_partial |= sent == Status::Pending || sent == Status::WouldBlock;
        assert(sent == Status::Sent || sent == Status::Pending ||
               sent == Status::WouldBlock);
      }
      if (received.status != Status::Message) {
        received = large_receiver.poll_receive();
        assert(received.status == Status::Message ||
               received.status == Status::Pending ||
               received.status == Status::WouldBlock);
      }
    }
    assert(saw_partial);
    assert(received.message.payload.size() == maximum.size() &&
           std::ranges::equal(received.message.payload, maximum));
    const auto held = received.message.payload.data();
    assert(large_sender.queue_send({{14, 3, 5, 7, 10, 0, 0, 1},
                                    config.kind, payload}) == Status::Queued);
    while ((sent = large_sender.poll_send()) != Status::Sent) {
      assert(Clock::now() < deadline);
      assert(sent == Status::Pending || sent == Status::WouldBlock);
    }
    assert(large_receiver.poll_receive().message.payload.data() == held);
    assert(large_receiver.release_received());
    assert(receive_status(large_receiver) == Status::Message);
    assert(std::ranges::equal(large_receiver.poll_receive().message.payload,
                              payload));
    assert(large_receiver.release_received());
  }
}

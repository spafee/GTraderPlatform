#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <gtrader/runtime/detail/tcp_auth_crypto_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <arpa/inet.h>
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <ranges>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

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
};
Sessions authenticate(const TcpAuthSourceV1& config) {
  const auto pair = loopback_pair();
  const auto deadline = Clock::now() + std::chrono::seconds(3);
  Sessions sessions;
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

std::array<std::uint8_t, 41> authenticated_payload(
    const TcpAuthSessionV1& session, const RuntimeMessageViewV1& message,
    std::uint64_t ordinal) {
  constexpr char label[] = "GTR-FRAME-C2S-V1";
  std::array<std::uint8_t, 41> payload{};
  payload[0] = message.payload[0];
  std::span<std::uint8_t> trailer{payload.data() + 1, 8};
  detail::put_be(trailer, ordinal);
  std::array<std::uint8_t, sizeof(label) - 1 + 8 +
      kRuntimeMessageHeaderSizeV1 + 1> transcript{};
  std::memcpy(transcript.data(), label, sizeof(label) - 1);
  std::span<std::uint8_t> cursor{transcript};
  cursor = cursor.subspan(sizeof(label) - 1);
  detail::put_be(cursor, ordinal);
  const auto encoded = encode_runtime_message_v1(message, cursor);
  assert(encoded.status == MessageWireStatusV1::Ok);
  std::span<std::uint8_t, 32> mac{payload.data() + 9, 32};
  assert(detail::tcp_auth_hmac_sha256_v1(session.session_key(), transcript,
                                         mac));
  return payload;
}
}  // namespace

int main() {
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
    auto tampered = authenticate(config);
    AuthenticatedTcpReceiverV1 checked(std::move(tampered.server));
    std::array<std::uint8_t, 41> forged{};
    forged[0] = 0x7f;
    forged[8] = 1;
    assert(send_raw(tampered.client->port(),
                    {event, config.kind, forged}) == Status::Sent);
    assert(receive_status(checked) == Status::InvalidFrame);
    assert(checked.poll_receive().status == Status::InvalidFrame);
  }
  {
    auto wrong_source = authenticate(config);
    AuthenticatedTcpReceiverV1 checked(std::move(wrong_source.server));
    std::array<std::uint8_t, 40> forged{};
    assert(send_raw(wrong_source.client->port(),
                    {{13, 3, 5, 99, 9, 0, 0, 1},
                     config.kind, forged}) == Status::Sent);
    assert(receive_status(checked) == Status::WrongSource);
  }
  {
    auto replay = authenticate(config);
    auto* raw_client = &replay.client->port();
    constexpr std::array<std::uint8_t, 1> one{0x45};
    const RuntimeMessageViewV1 original{event, config.kind, one};
    const auto duplicate = authenticated_payload(*replay.client, original, 1);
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
    assert(receive_status(checked) == Status::Message);
    assert(checked.release_received());
    assert(send_raw(*raw_client, {event, config.kind, duplicate}) == Status::Sent);
    assert(receive_status(checked) == Status::InvalidFrame);
  }
  {
    auto roles = authenticate(config);
    AuthenticatedTcpSenderV1 wrong_sender(std::move(roles.server));
    AuthenticatedTcpReceiverV1 wrong_receiver(std::move(roles.client));
    assert(wrong_sender.queue_send({event, config.kind, payload}) == Status::Closed);
    assert(wrong_receiver.poll_receive().status == Status::Closed);
  }
}

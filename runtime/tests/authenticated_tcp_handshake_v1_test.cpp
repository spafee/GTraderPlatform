#include <gtrader/runtime/authenticated_tcp_port_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace gtrader::runtime;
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
  TcpAuthSourceV1 value{3, 5, 7, 11, 0x54525031, {}};
  value.key.fill(0x6a);
  return value;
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
  {
    const auto pair = loopback_pair();
    const auto config = source();
    std::unique_ptr<TcpAuthSessionV1> server;
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    std::thread worker([&] {
      server = authenticate_tcp_server_v1(pair.server, config, deadline);
    });
    auto client = authenticate_tcp_client_v1(pair.client, config, deadline);
    worker.join();
    assert(client && server);
    assert(client->session_key() == server->session_key());
  }
  {
    const auto pair = loopback_pair();
    const auto config = source();
    auto wrong = config;
    wrong.key[0] ^= 1;
    std::unique_ptr<TcpAuthSessionV1> server;
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    std::thread worker([&] {
      server = authenticate_tcp_server_v1(pair.server, config, deadline);
    });
    auto client = authenticate_tcp_client_v1(pair.client, wrong, deadline);
    worker.join();
    assert(!client && !server);
  }
  {
    const auto pair = loopback_pair();
    auto invalid = source();
    invalid.key.fill(0);
    assert(!authenticate_tcp_client_v1(pair.client, invalid,
              Clock::now() + std::chrono::seconds(1)));
    assert(::close(pair.client) == -1 && errno == EBADF);
    ::close(pair.server);
  }
  {
    const auto pair = loopback_pair();
    const auto config = source();
    auto wrong = config;
    ++wrong.source_epoch;
    std::unique_ptr<TcpAuthSessionV1> server;
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    std::thread worker([&] {
      server = authenticate_tcp_server_v1(pair.server, config, deadline);
    });
    auto client = authenticate_tcp_client_v1(pair.client, wrong, deadline);
    worker.join();
    assert(!client && !server);
  }
  {
    const auto pair = loopback_pair();
    const auto start = Clock::now();
    assert(!authenticate_tcp_client_v1(pair.client, source(),
              start + std::chrono::milliseconds(25)));
    assert(Clock::now() - start < std::chrono::seconds(1));
    ::close(pair.server);
  }
  {
    const auto pair = loopback_pair();
    const std::array<std::uint8_t, 3> junk{'B', 'A', 'D'};
    assert(::send(pair.server, junk.data(), junk.size(), 0) ==
           static_cast<ssize_t>(junk.size()));
    assert(::close(pair.server) == 0);
    assert(!authenticate_tcp_client_v1(pair.client, source(),
              Clock::now() + std::chrono::seconds(1)));
  }
  {
    const auto pair = loopback_pair();
    const auto config = source();
    std::unique_ptr<TcpAuthSessionV1> server;
    std::thread worker([&] {
      server = authenticate_tcp_server_v1(pair.server, config,
          Clock::now() + std::chrono::seconds(2));
    });
    std::array<std::uint8_t, kRuntimeMessageHeaderSizeV1 + 1> frame{};
    constexpr std::array<std::uint8_t, 1> payload{0x7f};
    const auto encoded = encode_runtime_message_v1(
        {{2, config.tenant_id, config.partition_key, config.producer_id,
          2, 0, 0, 1}, config.kind, payload}, frame);
    assert(encoded.status == MessageWireStatusV1::Ok);
    assert(::send(pair.client, frame.data(), frame.size(), 0) ==
           static_cast<ssize_t>(frame.size()));
    worker.join();
    assert(!server);
    ::close(pair.client);
  }
  {
    const auto pair = loopback_pair();
    auto config = source();
    const HotPathIoScopeV1 scope;
    assert(!authenticate_tcp_client_v1(pair.client, config,
                                       Clock::now() + std::chrono::seconds(1)));
    assert(::close(pair.client) == -1 && errno == EBADF);
    ::close(pair.server);
  }
}

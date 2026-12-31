#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include "wire.hpp"
#include <atomic>
#include <chrono>
#include <mutex>
#include <utility>

namespace desk_wire {
#ifdef _WIN32
using Handle = SOCKET;
constexpr auto invalid = INVALID_SOCKET;
inline void closeSocket(Handle fd) {
  closesocket(fd);
}
inline bool again() {
  return WSAGetLastError() == WSAEWOULDBLOCK;
}
inline bool nonblock(Handle fd) {
  u_long on = 1;
  return ioctlsocket(fd, FIONBIO, &on) == 0;
}
inline bool networking() {
  struct Startup {
    WSADATA data{};
    bool ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    ~Startup() {
      if (ok) WSACleanup();
    }
  };
  static Startup s;
  return s.ok;
}
#else
using Handle = int;
constexpr int invalid = -1;
inline void closeSocket(Handle fd) {
  close(fd);
}
inline bool again() {
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == EINPROGRESS;
}
inline bool nonblock(Handle fd) {
  return fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}
inline bool networking() {
  return true;
}
#endif
inline int waitIO(Handle fd, bool write, int ms) {
#ifdef _WIN32
  WSAPOLLFD p{fd, short(write ? POLLOUT : POLLIN), 0};
  return WSAPoll(&p, 1, ms);
#else
  pollfd p{fd, short(write ? POLLOUT : POLLIN), 0};
  int rc = poll(&p, 1, ms);
  return rc < 0 && errno == EINTR ? 0 : rc;
#endif
}
inline sockaddr_in loopback(int port) {
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return addr;
}
inline int portNumber(std::string_view text) {
  if (text.size() > 5) return 0;
  int n = 0;
  for (char c : text) {
    if (c < '0' || c > '9') return 0;
    n = n * 10 + c - '0';
  }
  return n <= 65535 ? n : 0;
}
struct Endpoint {
  int port{};
  Op role{};
  bool parse(std::string_view url, bool md) {
    *this = {};
    constexpr std::string_view prefix = "gt://127.0.0.1:";
    if (url.substr(0, prefix.size()) != prefix) return false;
    url.remove_prefix(prefix.size());
    auto split = url.find('/');
    if (split == url.npos) return false;
    auto mode = url.substr(split);
    if (md && mode == "/md")
      role = Op::market;
    else if (md && mode == "/md-partial")
      role = Op::partialBook;
    else if (md && mode == "/md-offline")
      role = Op::workingBook;
    else if (!md && mode == "/partial")
      role = Op::partial;
    else if (!md && mode == "/offline")
      role = Op::working;
    else
      return false;
    port = portNumber(url.substr(0, split));
    return port != 0;
  }
};

// Only the I/O owner touches the socket. SPI threads append bounded copies.
class Stream {
  Handle fd = invalid;
  std::mutex mutex;
  std::string pending, sending, input;
  size_t sent{};
  std::atomic<bool> failed{};

 public:
  ~Stream() {
    if (fd != invalid) closeSocket(fd);
  }
  bool attach(Handle socket) {
    fd = socket;
    if (fd == invalid || !nonblock(fd)) return false;
    int on = 1;
#ifdef SO_NOSIGPIPE
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on)) return false;
#endif
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof on) == 0;
  }
  int queue(std::string bytes) {
    std::lock_guard<std::mutex> lock(mutex);
    if (failed || bytes.empty()) return -1;
    if (pending.size() + bytes.size() > 1024 * 1024) return -2;
    pending += bytes;
    return 0;
  }
  void publish(std::string bytes) {
    if (queue(std::move(bytes))) failed = true;
  }
  template <class Receive>
  bool pump(Receive receive, int ms) {
    if (failed) return false;
    if (sent == sending.size()) {
      std::lock_guard<std::mutex> lock(mutex);
      sending.clear();
      pending.swap(sending);
      sent = 0;
    }
    if (!sending.empty()) {
#ifdef MSG_NOSIGNAL
      constexpr int flags = MSG_NOSIGNAL;
#else
      constexpr int flags = 0;
#endif
      auto n = send(fd, sending.data() + sent, int(sending.size() - sent), flags);
      if (n > 0)
        sent += size_t(n);
      else if (!n || !again())
        return false;
    }
    if (ms && waitIO(fd, false, ms) == 0) return true;
    char buffer[16384];
    auto n = recv(fd, buffer, sizeof buffer, 0);
    if (n <= 0) return n < 0 && again();
    input.append(buffer, size_t(n));
    size_t offset = 0;
    while (input.size() - offset >= 4) {
      uint32_t length{};
      std::memcpy(&length, input.data() + offset, 4);
      length = ntohl(length);
      if (!length || length > maxFrame) return false;
      if (input.size() - offset < length + 4) break;
      Message m(Op::error);
      m.data.reading = true;
      m.data.bytes.assign(input, offset + 4, length);
      m.header();
      if (!m.data.valid || !receive(m)) return false;
      offset += length + 4;
    }
    input.erase(0, offset);
    return true;
  }
  template <class Stop, class Receive>
  void run(Endpoint ep, Stop stop, Receive receive) {
    if (!networking() || !attach(socket(AF_INET, SOCK_STREAM, 0))) return;
    auto addr = loopback(ep.port);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr)) {
      if (!again() || waitIO(fd, true, 1500) <= 0) return;
      int error{};
#ifdef _WIN32
      int size = sizeof error;
#else
      socklen_t size = sizeof error;
#endif
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size) || error) return;
    }
    publish(Message(ep.role).pack());
    bool ready = false;
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(4);
    auto ping = Clock::now() + std::chrono::seconds(2);
    while (!stop() && Clock::now() < deadline) {
      if (ready && Clock::now() >= ping) {
        publish(Message(Op::ping).pack());
        ping = Clock::now() + std::chrono::seconds(2);
      }
      if (!pump(
              [&](Message& m) {
                if (stop() || (m.op == Op::ready) == ready) return false;
                if (!ready || m.op == Op::pong) deadline = Clock::now() + std::chrono::seconds(8);
                if (m.op == Op::pong) return !m.present && m.done();
                ready = true;
                return receive(m);
              },
              3))
        break;
    }
  }
};
}  // namespace desk_wire

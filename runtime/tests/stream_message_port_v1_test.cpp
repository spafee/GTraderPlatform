#include <gtrader/runtime/stream_message_port_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <netinet/in.h>
#include <numeric>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace gtrader::runtime;

namespace {
using Status=StreamMessageStatusV1;
constexpr EventEnvelopeV1 kEvent{11,1,7,9,4,3,2};
constexpr std::array<std::uint8_t,3> kPayload{0,0xcc,0xff};
constexpr RuntimeMessageViewV1 kMessage{kEvent,42,kPayload};

template<class T,class Poll>
T wait_for(Poll poll,T pending,T blocked) {
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  auto status=poll();
  while ((status==pending || status==blocked) &&
         std::chrono::steady_clock::now()<deadline) {
    std::this_thread::yield();
    status=poll();
  }
  return status;
}

std::array<int,2> unix_pair() {
  std::array<int,2> pair{};
  assert(::socketpair(AF_UNIX,SOCK_STREAM,0,pair.data())==0);
  return pair;
}

std::array<int,2> loopback_pair() {
  const int server=::socket(AF_INET,SOCK_STREAM,0);
  const int client=::socket(AF_INET,SOCK_STREAM,0);
  assert(server>=0 && client>=0);
  sockaddr_in address{};
  address.sin_family=AF_INET;
  address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  assert(::bind(server,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0);
  assert(::listen(server,1)==0);
  socklen_t size=sizeof(address);
  assert(::getsockname(server,reinterpret_cast<sockaddr*>(&address),&size)==0);
  assert(::connect(client,reinterpret_cast<sockaddr*>(&address),size)==0);
  const int accepted=::accept(server,nullptr,nullptr);
  assert(accepted>=0 && ::close(server)==0);
  return {client,accepted};
}

void exchange(std::array<int,2> pair) {
  StreamMessagePortV1 sender(pair[0]);
  StreamMessagePortV1 receiver(pair[1]);
  const int file_flags=::fcntl(pair[0],F_GETFL);
  const int descriptor_flags=::fcntl(pair[0],F_GETFD);
  assert(file_flags>=0 && (file_flags&O_NONBLOCK)!=0 &&
         descriptor_flags>=0 && (descriptor_flags&FD_CLOEXEC)!=0);
  assert(sender.poll_send()==Status::Idle);
  assert(receiver.poll_receive().status==Status::WouldBlock);
  assert(sender.queue_send({kEvent,0,kPayload})==Status::InvalidFrame);
  assert(sender.queue_send(kMessage)==Status::Queued);
  assert(sender.queue_send(kMessage)==Status::Backpressure);
  {
    const HotPathIoScopeV1 scope;
    assert(sender.poll_send()==Status::Forbidden);
    assert(receiver.poll_receive().status==Status::Forbidden);
  }
  const auto flush=[&] { return sender.poll_send(); };
  assert(wait_for<Status>(flush,Status::Pending,Status::WouldBlock)==Status::Sent);
  assert(sender.queue_send({kEvent,43,{}})==Status::Queued);
  assert(wait_for<Status>(flush,Status::Pending,Status::WouldBlock)==Status::Sent);
  const auto receive=[&] { return receiver.poll_receive().status; };
  assert(wait_for<Status>(receive,Status::Pending,Status::WouldBlock)==Status::Message);
  const auto first=receiver.poll_receive();
  assert(first.message.kind==42 &&
         identity_of(first.message.envelope)==identity_of(kEvent) &&
         std::ranges::equal(first.message.payload,kPayload));
  assert(receiver.poll_receive().message.payload.data()==first.message.payload.data());
  assert(receiver.release_received() && !receiver.release_received());
  assert(wait_for<Status>(receive,Status::Pending,Status::WouldBlock)==Status::Message);
  const auto second=receiver.poll_receive();
  assert(second.message.kind==43 && second.message.payload.empty());
  assert(receiver.release_received());
  assert(receiver.poll_receive().status==Status::WouldBlock);
}

void partial_writes_and_reads() {
  const auto pair=unix_pair();
  const int send_buffer_size=2048;
  assert(::setsockopt(pair[0],SOL_SOCKET,SO_SNDBUF,&send_buffer_size,
                      sizeof(send_buffer_size))==0);
  StreamMessagePortV1 sender(pair[0]);
  StreamMessagePortV1 receiver(pair[1]);
  std::array<std::uint8_t,kRuntimeMessageMaxPayloadV1> payload{};
  std::iota(payload.begin(),payload.end(),std::uint8_t{0});
  assert(sender.queue_send({kEvent,51,payload})==Status::Queued);
  assert(sender.poll_send()==Status::Pending);
  const auto flush=[&] { return sender.poll_send(); };
  assert(wait_for<Status>(flush,Status::Pending,Status::Pending)==Status::WouldBlock);
  assert(sender.queue_send(kMessage)==Status::Backpressure);

  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  auto sent=Status::Pending;
  StreamMessageReceiveV1 received{Status::Pending,{}};
  while (received.status!=Status::Message) {
    assert(std::chrono::steady_clock::now()<deadline);
    if (sent!=Status::Sent) {
      sent=sender.poll_send();
      assert(sent==Status::Sent || sent==Status::Pending || sent==Status::WouldBlock);
    }
    received=receiver.poll_receive();
    assert(received.status==Status::Message || received.status==Status::Pending ||
           received.status==Status::WouldBlock);
  }
  assert(sent==Status::Sent && received.message.kind==51 &&
         std::ranges::equal(received.message.payload,payload));
  assert(receiver.release_received() && sender.poll_send()==Status::Idle);
}

void unix_process_boundary() {
  const auto pair=unix_pair();
  // Adopt while the peer is connected so the child can exit before receive.
  StreamMessagePortV1 receiver(pair[1]);
  const auto producer=::fork();
  assert(producer>=0);
  if (producer==0) {
    assert(::close(pair[1])==0);
    StreamMessagePortV1 sender(pair[0]);
    assert(sender.queue_send(kMessage)==Status::Queued);
    const auto flush=[&] { return sender.poll_send(); };
    assert(wait_for<Status>(flush,Status::Pending,Status::WouldBlock)==Status::Sent);
    ::_exit(0);
  }
  assert(::close(pair[0])==0);
  int status{};
  assert(::waitpid(producer,&status,0)==producer &&
         WIFEXITED(status) && WEXITSTATUS(status)==0);
  const auto receive=[&] { return receiver.poll_receive().status; };
  assert(wait_for<Status>(receive,Status::Pending,Status::WouldBlock)==Status::Message);
  assert(std::ranges::equal(receiver.poll_receive().message.payload,kPayload));
  assert(receiver.release_received());
  assert(receiver.poll_receive().status==Status::Closed);
}

void invalid_descriptor() {
  const int descriptor=::socket(AF_UNIX,SOCK_DGRAM,0);
  assert(descriptor>=0);
  StreamMessagePortV1 port(descriptor);
  assert(!port.valid());
  assert(port.poll_receive().status==Status::InvalidSocket);
  assert(port.queue_send(kMessage)==Status::InvalidSocket);
  assert(::fcntl(descriptor,F_GETFD)==-1 && errno==EBADF);
}

void reply_after_peer_half_close() {
  const auto pair=unix_pair();
  StreamMessagePortV1 request_port(pair[0]);
  StreamMessagePortV1 response_port(pair[1]);
  assert(request_port.queue_send(kMessage)==Status::Queued);
  const auto send_request=[&] { return request_port.poll_send(); };
  assert(wait_for<Status>(send_request,Status::Pending,Status::WouldBlock)==Status::Sent);
  assert(::shutdown(pair[0],SHUT_WR)==0);
  const auto receive_request=[&] { return response_port.poll_receive().status; };
  assert(wait_for<Status>(receive_request,Status::Pending,Status::WouldBlock)==
         Status::Message);
  assert(response_port.release_received());
  assert(response_port.queue_send({kEvent,52,kPayload})==Status::Queued);
  assert(receive_request()==Status::Closed);
  const auto send_response=[&] { return response_port.poll_send(); };
  assert(wait_for<Status>(send_response,Status::Pending,Status::WouldBlock)==Status::Sent);
  const auto receive_response=[&] { return request_port.poll_receive().status; };
  assert(wait_for<Status>(receive_response,Status::Pending,Status::WouldBlock)==
         Status::Message);
  assert(request_port.poll_receive().message.kind==52);
  assert(request_port.release_received() && receive_request()==Status::Closed);
}

void truncated_frame() {
  const auto pair=unix_pair();
  StreamMessagePortV1 receiver(pair[1]);
  std::array<std::uint8_t,kRuntimeMessageHeaderSizeV1+kPayload.size()> bytes{};
  assert(encode_runtime_message_v1(kMessage,bytes).status==MessageWireStatusV1::Ok);
  const auto fragment=bytes.size()-1;
  assert(::send(pair[0],bytes.data(),fragment,0)==static_cast<ssize_t>(fragment));
  assert(::close(pair[0])==0);
  const auto receive=[&] { return receiver.poll_receive().status; };
  assert(wait_for<Status>(receive,Status::Pending,Status::WouldBlock)==Status::Truncated);
  assert(receiver.poll_receive().status==Status::Truncated);
}

void peer_closed_or_malformed() {
  {
    const auto pair=unix_pair();
    StreamMessagePortV1 sender(pair[0]);
    assert(sender.queue_send(kMessage)==Status::Queued);
    assert(::close(pair[1])==0);
    assert(sender.poll_send()==Status::Closed);
    assert(sender.poll_send()==Status::Closed);
  }
  const auto pair=unix_pair();
  StreamMessagePortV1 receiver(pair[1]);
  const std::array<std::uint8_t,kRuntimeMessageHeaderSizeV1> malformed{};
  assert(::send(pair[0],malformed.data(),malformed.size(),0)==
         static_cast<ssize_t>(malformed.size()));
  const auto receive=[&] { return receiver.poll_receive().status; };
  assert(wait_for<Status>(receive,Status::Pending,Status::WouldBlock)==Status::InvalidFrame);
  assert(!receiver.release_received() && ::close(pair[0])==0);
}
} // namespace

int main() {
  exchange(unix_pair());
  exchange(loopback_pair());
  partial_writes_and_reads();
  unix_process_boundary();
  invalid_descriptor();
  reply_after_peer_half_close();
  truncated_frame();
  peer_closed_or_malformed();
}

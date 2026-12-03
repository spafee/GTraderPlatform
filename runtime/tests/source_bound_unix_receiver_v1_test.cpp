#include <gtrader/runtime/source_bound_unix_receiver_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace gtrader::runtime;

namespace {
using Status=StreamMessageStatusV1;
constexpr EventEnvelopeV1 kEvent{11,1,7,9,4,3,2};
constexpr std::array<std::uint8_t,3> kPayload{1,2,3};
constexpr RuntimeMessageViewV1 kMessage{kEvent,42,kPayload};

std::array<int,2> pair() {
  std::array<int,2> result{};
  assert(::socketpair(AF_UNIX,SOCK_STREAM,0,result.data())==0);
  return result;
}

Status send(StreamMessagePortV1& sender,const RuntimeMessageViewV1& message) {
  assert(sender.queue_send(message)==Status::Queued);
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  for (;;) {
    const auto status=sender.poll_send();
    if (status==Status::Sent) return status;
    assert((status==Status::Pending || status==Status::WouldBlock) &&
           std::chrono::steady_clock::now()<deadline);
    std::this_thread::yield();
  }
}

StreamMessageReceiveV1 receive(SourceBoundUnixReceiverV1& receiver) {
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  for (;;) {
    const auto result=receiver.poll_receive();
    if (result.status!=Status::Pending && result.status!=Status::WouldBlock)
      return result;
    assert(std::chrono::steady_clock::now()<deadline);
    std::this_thread::yield();
  }
}

void authorized_forked_publisher() {
  const std::string path="/tmp/gtrader-bound-"+std::to_string(::getpid());
  const int listener=::socket(AF_UNIX,SOCK_STREAM,0);
  assert(listener>=0);
  sockaddr_un address{};
  address.sun_family=AF_UNIX;
  assert(path.size()<sizeof(address.sun_path));
  path.copy(address.sun_path,path.size());
  const int removed=::unlink(path.c_str());
  assert(removed==0 || errno==ENOENT);
  assert(::bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0);
  assert(::listen(listener,1)==0);
  std::array<int,2> keepalive{};
  assert(::pipe(keepalive.data())==0);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    assert(::close(listener)==0);
    assert(::close(keepalive[1])==0);
    const int connector=::socket(AF_UNIX,SOCK_STREAM,0);
    assert(connector>=0);
    assert(::connect(connector,reinterpret_cast<sockaddr*>(&address),
                     sizeof(address))==0);
    StreamMessagePortV1 sender(connector);
    assert(send(sender,kMessage)==Status::Sent);
    pollfd release_ready{keepalive[0],POLLIN,0};
    assert(::poll(&release_ready,1,5000)==1 && (release_ready.revents&POLLIN));
    char release{};
    assert(::read(keepalive[0],&release,1)==1 && release=='R');
    assert(::close(keepalive[0])==0);
    ::_exit(0);
  }
  assert(::close(keepalive[0])==0);
  pollfd connection_ready{listener,POLLIN,0};
  assert(::poll(&connection_ready,1,5000)==1 &&
         (connection_ready.revents&POLLIN));
  const int accepted=::accept(listener,nullptr,nullptr);
  assert(accepted>=0 && ::close(listener)==0 && ::unlink(path.c_str())==0);
  SourceBoundUnixReceiverV1 receiver(accepted,
      {1,7,9,42,::geteuid(),::getegid()});
  assert(receiver.valid());
  assert(::write(keepalive[1],"R",1)==1 && ::close(keepalive[1])==0);
  const auto observed=receive(receiver);
  assert(observed.status==Status::Message && observed.message.kind==42 &&
         observed.message.envelope.partition_key==7 &&
         observed.message.payload.size()==kPayload.size());
  assert(receiver.poll_receive().message.payload.data()==observed.message.payload.data());
  assert(receiver.release_received() && !receiver.release_received());
  int child_status{};
  assert(::waitpid(child,&child_status,0)==child && WIFEXITED(child_status) &&
         WEXITSTATUS(child_status)==0);
  assert(receive(receiver).status==Status::Closed);
}

void wrong_peer_is_closed() {
  const auto sockets=pair();
  SourceBoundUnixReceiverV1 receiver(sockets[1],
      {1,7,9,42,static_cast<uid_t>(::geteuid()+1),::getegid()});
  assert(!receiver.valid());
  assert(receiver.poll_receive().status==Status::InvalidSocket);
  assert(::fcntl(sockets[1],F_GETFD)==-1 && errno==EBADF);
  assert(::close(sockets[0])==0);
  const auto wrong_group=pair();
  SourceBoundUnixReceiverV1 group_receiver(wrong_group[1],
      {1,7,9,42,::geteuid(),static_cast<gid_t>(::getegid()+1)});
  assert(!group_receiver.valid());
  assert(::fcntl(wrong_group[1],F_GETFD)==-1 && errno==EBADF);
  assert(::close(wrong_group[0])==0);
  const auto invalid_scope=pair();
  SourceBoundUnixReceiverV1 invalid_receiver(invalid_scope[1],
      {1,0,9,42,::geteuid(),::getegid()});
  assert(!invalid_receiver.valid());
  assert(::fcntl(invalid_scope[1],F_GETFD)==-1 && errno==EBADF);
  assert(::close(invalid_scope[0])==0);
}

void tcp_is_rejected() {
  const int listener=::socket(AF_INET,SOCK_STREAM,0);
  const int client=::socket(AF_INET,SOCK_STREAM,0);
  assert(listener>=0 && client>=0);
  sockaddr_in address{};
  address.sin_family=AF_INET;
  address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  assert(::bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address))==0);
  assert(::listen(listener,1)==0);
  socklen_t size=sizeof(address);
  assert(::getsockname(listener,reinterpret_cast<sockaddr*>(&address),&size)==0);
  assert(::connect(client,reinterpret_cast<sockaddr*>(&address),size)==0);
  const int accepted=::accept(listener,nullptr,nullptr);
  assert(accepted>=0 && ::close(listener)==0);
  SourceBoundUnixReceiverV1 receiver(accepted,
      {1,7,9,42,::geteuid(),::getegid()});
  assert(!receiver.valid());
  assert(::fcntl(accepted,F_GETFD)==-1 && errno==EBADF);
  assert(::close(client)==0);
}

void wrong_source_is_closed() {
  const auto sockets=pair();
  SourceBoundUnixReceiverV1 receiver(sockets[1],
      {1,7,9,42,::geteuid(),::getegid()});
  StreamMessagePortV1 sender(sockets[0]);
  auto wrong=kMessage;
  ++wrong.envelope.producer_id;
  assert(send(sender,wrong)==Status::Sent);
  const auto observed=receive(receiver);
  assert(observed.status==Status::WrongSource && observed.message.payload.empty());
  assert(!receiver.valid() && !receiver.release_received());
  assert(receiver.poll_receive().status==Status::WrongSource);
  assert(sender.queue_send(kMessage)==Status::Queued);
  assert(sender.poll_send()==Status::Closed);
}

void hot_path_forbidden() {
  const auto sockets=pair();
  SourceBoundUnixReceiverV1 receiver(sockets[1],
      {1,7,9,42,::geteuid(),::getegid()});
  assert(::close(sockets[0])==0);
  const HotPathIoScopeV1 scope;
  assert(receiver.poll_receive().status==Status::Forbidden);
}
} // namespace

int main() {
  authorized_forked_publisher();
  wrong_peer_is_closed();
  tcp_is_rejected();
  wrong_source_is_closed();
  hot_path_forbidden();
}

#include <gtrader/runtime/stream_message_port_v1.hpp>

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace gtrader::runtime {
namespace {

using Status=StreamMessageStatusV1;

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags=MSG_NOSIGNAL;
#elif defined(SO_NOSIGPIPE)
constexpr int kSendFlags=0;
#else
#error A per-socket or per-send SIGPIPE guard is required
#endif

bool prepare_socket(int descriptor) noexcept {
  int type{};
  socklen_t type_size=sizeof(type);
  sockaddr_storage peer{};
  socklen_t peer_size=sizeof(peer);
  if (::getsockopt(descriptor,SOL_SOCKET,SO_TYPE,&type,&type_size)!=0 ||
      type!=SOCK_STREAM ||
      ::getpeername(descriptor,reinterpret_cast<sockaddr*>(&peer),&peer_size)!=0)
    return false;

#if !defined(MSG_NOSIGNAL) && defined(SO_NOSIGPIPE)
  const int enabled=1;
  if (::setsockopt(descriptor,SOL_SOCKET,SO_NOSIGPIPE,&enabled,sizeof(enabled))!=0)
    return false;
#endif

  const int file_flags=::fcntl(descriptor,F_GETFL);
  const int descriptor_flags=::fcntl(descriptor,F_GETFD);
  return file_flags>=0 && descriptor_flags>=0 &&
         ::fcntl(descriptor,F_SETFL,file_flags|O_NONBLOCK)==0 &&
         ::fcntl(descriptor,F_SETFD,descriptor_flags|FD_CLOEXEC)==0;
}

Status socket_error(int error) noexcept {
  if (error==EAGAIN || error==EWOULDBLOCK) return Status::WouldBlock;
  if (error==EINTR) return Status::Pending;
  if (error==EPIPE || error==ECONNRESET || error==ENOTCONN)
    return Status::Closed;
  return Status::IoError;
}

} // namespace

StreamMessagePortV1::StreamMessagePortV1(int connected_descriptor) noexcept
    :descriptor_(connected_descriptor) {
  if (descriptor_>=0 && !prepare_socket(descriptor_))
    terminate(Status::InvalidSocket);
}

StreamMessagePortV1::~StreamMessagePortV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

Status StreamMessagePortV1::terminate(Status status) noexcept {
  ::close(descriptor_);
  descriptor_=-1;
  terminal_=status;
  return status;
}

Status StreamMessagePortV1::queue_send(const RuntimeMessageViewV1& message) noexcept {
  if (descriptor_<0) return terminal_;
  if (send_size_!=0) return Status::Backpressure;
  const auto encoded=encode_runtime_message_v1(message,send_buffer_);
  if (encoded.status!=MessageWireStatusV1::Ok) return Status::InvalidFrame;
  send_size_=encoded.size;
  return Status::Queued;
}

Status StreamMessagePortV1::poll_send() noexcept {
  if (HotPathIoScopeV1::active()) return Status::Forbidden;
  if (descriptor_<0) return terminal_;
  if (send_size_==0) return Status::Idle;

  const auto sent=::send(descriptor_,send_buffer_.data()+send_offset_,
                         send_size_-send_offset_,kSendFlags);
  if (sent<0) {
    const auto status=socket_error(errno);
    return status==Status::WouldBlock || status==Status::Pending ?
           status : terminate(status);
  }
  if (sent==0) return terminate(Status::IoError);
  send_offset_+=static_cast<std::size_t>(sent);
  if (send_offset_<send_size_) return Status::Pending;
  send_size_=0;
  send_offset_=0;
  return Status::Sent;
}

StreamMessageReceiveV1 StreamMessagePortV1::poll_receive() noexcept {
  if (HotPathIoScopeV1::active()) return {Status::Forbidden,{}};
  if (received_) return {Status::Message,received_message_};
  if (descriptor_<0) return {terminal_,{}};
  if (receive_closed_) return {Status::Closed,{}};

  const auto count=::recv(descriptor_,receive_buffer_.data()+received_size_,
                          receive_target_-received_size_,0);
  if (count<0) {
    const auto status=socket_error(errno);
    if (status==Status::WouldBlock || status==Status::Pending)
      return {status,{}};
    return {terminate(status),{}};
  }
  if (count==0) {
    if (received_size_!=0) return {terminate(Status::Truncated),{}};
    receive_closed_=true;
    return {Status::Closed,{}};
  }
  received_size_+=static_cast<std::size_t>(count);
  if (received_size_<receive_target_) return {Status::Pending,{}};
  if (receive_target_==kRuntimeMessageHeaderSizeV1) {
    const auto header=inspect_runtime_message_header_v1(
        std::span{receive_buffer_}.first(received_size_));
    if (header.status!=MessageWireStatusV1::Ok)
      return {terminate(Status::InvalidFrame),{}};
    receive_target_=header.size;
    if (received_size_<receive_target_) return {Status::Pending,{}};
  }

  const auto decoded=decode_runtime_message_v1(
      std::span{receive_buffer_}.first(received_size_));
  if (decoded.status!=MessageWireStatusV1::Ok)
    return {terminate(Status::InvalidFrame),{}};
  received_=true;
  received_message_=decoded.message;
  return {Status::Message,received_message_};
}

bool StreamMessagePortV1::release_received() noexcept {
  if (!received_) return false;
  received_=false;
  received_size_=0;
  receive_target_=kRuntimeMessageHeaderSizeV1;
  received_message_={};
  return true;
}

} // namespace gtrader::runtime

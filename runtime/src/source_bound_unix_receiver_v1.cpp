#include <gtrader/runtime/source_bound_unix_receiver_v1.hpp>

#include <sys/socket.h>
#include <unistd.h>
#include <new>

namespace gtrader::runtime {
namespace {

bool peer_matches(int descriptor,const UnixMessageSourceV1& source) noexcept {
  if (descriptor<0 || source.tenant_id==0 || source.partition_key==0 ||
      source.producer_id==0 || source.kind==0) return false;
  int type{};
  socklen_t type_size=sizeof(type);
  sockaddr_storage peer{};
  socklen_t peer_size=sizeof(peer);
  if (::getsockopt(descriptor,SOL_SOCKET,SO_TYPE,&type,&type_size)!=0 ||
      type!=SOCK_STREAM ||
      ::getpeername(descriptor,reinterpret_cast<sockaddr*>(&peer),&peer_size)!=0 ||
      peer.ss_family!=AF_UNIX) return false;
#if defined(__linux__)
  struct ucred credentials{};
  socklen_t credential_size=sizeof(credentials);
  return ::getsockopt(descriptor,SOL_SOCKET,SO_PEERCRED,&credentials,
                      &credential_size)==0 &&
         credential_size==sizeof(credentials) &&
         credentials.uid==source.peer_uid && credentials.gid==source.peer_gid;
#elif defined(__APPLE__)
  uid_t uid{};
  gid_t gid{};
  return ::getpeereid(descriptor,&uid,&gid)==0 &&
         uid==source.peer_uid && gid==source.peer_gid;
#else
  return false;
#endif
}

} // namespace

SourceBoundUnixReceiverV1::SourceBoundUnixReceiverV1(
    int connected_descriptor,UnixMessageSourceV1 source) noexcept
    :source_(source) {
  if (!peer_matches(connected_descriptor,source_)) {
    if (connected_descriptor>=0) ::close(connected_descriptor);
    return;
  }
  port_.reset(new (std::nothrow) StreamMessagePortV1(connected_descriptor));
  if (!port_) ::close(connected_descriptor);
  else if (!port_->valid()) port_.reset();
}

SourceBoundUnixReceiverV1::~SourceBoundUnixReceiverV1()=default;

StreamMessageReceiveV1 SourceBoundUnixReceiverV1::poll_receive() noexcept {
  if (!port_) return {terminal_,{}};
  const auto received=port_->poll_receive();
  if (received.status!=StreamMessageStatusV1::Message) return received;
  const auto& envelope=received.message.envelope;
  if (envelope.tenant_id==source_.tenant_id &&
      envelope.partition_key==source_.partition_key &&
      envelope.producer_id==source_.producer_id &&
      received.message.kind==source_.kind) return received;
  port_.reset();
  terminal_=StreamMessageStatusV1::WrongSource;
  return {terminal_,{}};
}

bool SourceBoundUnixReceiverV1::release_received() noexcept {
  return port_ && port_->release_received();
}

} // namespace gtrader::runtime

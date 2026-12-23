#include "route_publication_gate_v1.hpp"
#include <gtrader/execution_projection/route_storage_monitor_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <fcntl.h>
#include <cstring>
#include <cerrno>
#include <limits>
#include <sys/stat.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
#include <thread>
#endif

namespace gtrader::execution_projection {
namespace {
std::int64_t now_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool pinned(const struct stat& info,const RouteStartPermitV1& permit,off_t size) noexcept {
  return S_ISREG(info.st_mode) && info.st_nlink==1 && info.st_size==size &&
      static_cast<std::uint64_t>(info.st_dev)==permit.file.device &&
      info.st_ino==permit.file.inode;
}
bool current(int fd,const RouteStartPermitV1& permit,off_t size) noexcept {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 && pinned(opened,permit,size) &&
         ::lstat(permit.path.c_str(),&named)==0 && pinned(named,permit,size);
}
void close_pair(int fd,int socket) noexcept {
  if (fd>=0) ::close(fd);
  if (socket>=0) ::close(socket);
}
// Local datagram ABI. Encode only the fixed-width fields, never struct
// padding. An extra receive byte exposes oversized/truncated datagrams.
// Distinct datagram sizes separate registration from single-use checks.
using Check=std::array<std::uint64_t,3>;
static_assert(sizeof(Check)==24);
Check challenge(std::uint64_t count,std::uint64_t sequence) noexcept {
  return {0x4732434845434b31ULL,count,sequence};
}
using Packet=std::array<std::uint8_t,64>;
Packet packet(std::uint64_t index,const ems::Gro2PrefixCutV1& cut) noexcept {
  Packet result{};
  std::memcpy(result.data(),&index,8);
  std::memcpy(result.data()+8,&cut.device,8);
  std::memcpy(result.data()+16,&cut.inode,8);
  std::memcpy(result.data()+24,&cut.byte_cut,8);
  std::memcpy(result.data()+32,cut.sha256.data(),32);
  return result;
}
bool same(const ems::Gro2PrefixCutV1& a,const ems::Gro2PrefixCutV1& b) noexcept {
  return a.device==b.device && a.inode==b.inode && a.byte_cut==b.byte_cut && a.sha256==b.sha256;
}
} // namespace

RouteStorageMonitorV1::Coverage::Coverage(const ems::Gro2SplitSnapshotV1& snapshot)
    :segment_bytes(snapshot.active_segment_frames*ems::Gro2FrameV1{}.size()),
     source(snapshot.source_path),replica(snapshot.archive.path/"0.gro2") {
  const auto& a=snapshot.archive;
  const auto& file=a.segments.front();
  original={a.source.device,a.source.inode,a.packed_bytes,file.sha256};
  copy={file.file.device,file.file.inode,a.packed_bytes,file.sha256};
}
RouteStorageMonitorV1::Coverage::~Coverage() {
  if (socket>=0) ::close(socket);
}
std::filesystem::path RouteStorageMonitorV1::Coverage::path() const {
  if (!next) return source;
  if (next==1) return replica;
  return ems::gro2_continuation_path_v1(source,next-2);
}
bool RouteStorageMonitorV1::Coverage::accepts(const ems::Gro2PrefixCutV1& cut) const noexcept {
  if (!next) return same(cut,original);
  if (next==1) return same(cut,copy);
  return next<std::numeric_limits<std::size_t>::max() && cut.inode &&
         cut.byte_cut==segment_bytes;
}

RouteStorageMonitorV1::Channel RouteStorageMonitorV1::tracking(
    const RouteStartPermitV1& permit,const ems::Gro2SplitSnapshotV1& snapshot,
    std::chrono::milliseconds timeout) {
  if (timeout.count()<=0 || timeout.count()>60000 ||
      !snapshot.archive.packed_bytes || snapshot.archive.segments.size()!=1 ||
      !snapshot.active_segment_frames ||
      snapshot.active_segment_frames>32U*1024U*1024U/ems::Gro2FrameV1{}.size()) return {};
  auto pair=create(permit,timeout);
  if (!pair.receiver) return {};
  auto& sender=pair.receiver->coverage_;
  auto& provider=pair.reporter->coverage_;
  sender=std::make_unique<Coverage>(snapshot);
  provider=std::make_unique<Coverage>(snapshot);
  int sockets[2];
  if (::socketpair(AF_UNIX,SOCK_DGRAM,0,sockets)!=0) return {};
  sender->socket=sockets[0];
  provider->socket=sockets[1];
  for (int fd:sockets) if (::fcntl(fd,F_SETFD,FD_CLOEXEC)<0) return {};
  return pair;
}

RouteStorageMonitorV1::Channel RouteStorageMonitorV1::checked_tracking(
    const RouteStartPermitV1& permit,const ems::Gro2SplitSnapshotV1& snapshot,
    std::chrono::milliseconds timeout,std::chrono::milliseconds reply_budget) {
  if (reply_budget.count()<=0 || reply_budget>=timeout || reply_budget.count()>50) return {};
  auto pair=tracking(permit,snapshot,timeout);
  if (!pair.receiver) return {};
  auto gate=detail::RoutePublicationGateV1::create();
  if (!gate) return {};
  pair.receiver->coverage_->gate=pair.reporter->coverage_->gate=std::move(gate);
  pair.receiver->coverage_->reply_ms=pair.reporter->coverage_->reply_ms=
      static_cast<int>(reply_budget.count());
  return pair;
}

bool RouteStorageMonitorV1::Reporter::arm(const ems::Gro2ProtectedPayloadV1& mirror) {
  if (sent_ || !coverage_ || watch_ || runtime::HotPathIoScopeV1::active()) return false;
  watch_=ems::Gro2PayloadWatchV1::bind(mirror,coverage_->copy);
  return watch_!=nullptr;
}

bool RouteStorageMonitorV1::Reporter::live() const noexcept {
  const auto t=now_ns();
  return t>=last_ns_ && t-last_ns_<timeout_ns_;
}

bool RouteStorageMonitorV1::Reporter::inspect() {
  if (!live() || !watch_ || !watch_->unchanged()) return false;
  auto& state=*coverage_;
  std::array<std::uint8_t,65> data{};
  const auto n=::recv(state.socket,data.data(),data.size(),MSG_DONTWAIT);
  if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) return true;
  if (state.reply_ms && n==static_cast<ssize_t>(sizeof(Check))) {
    if (state.next<2 || state.checks==UINT64_MAX) return false;
    const auto expected=challenge(state.next,state.checks+1);
    if (std::memcmp(data.data(),expected.data(),sizeof expected) ||
        !watch_->unchanged() || !live() || !state.gate ||
        !state.gate->issue(state.checks+1) ||
        ::send(state.socket,expected.data(),sizeof expected,MSG_DONTWAIT)!=sizeof expected)
      return false;
    ++state.checks;
    return true;
  }
  if (n!=64) return false;
  ems::Gro2PrefixCutV1 cut;
  std::memcpy(&cut.device,data.data()+8,8);
  std::memcpy(&cut.inode,data.data()+16,8);
  std::memcpy(&cut.byte_cut,data.data()+24,8);
  std::memcpy(cut.sha256.data(),data.data()+32,32);
  const auto ack=packet(state.next,cut);
  if (std::memcmp(data.data(),ack.data(),ack.size()) || !state.accepts(cut) ||
      !watch_->cover(state.path(),cut) || !watch_->unchanged() || !live() ||
      ::send(state.socket,ack.data(),ack.size(),MSG_DONTWAIT)!=64) return false;
  ++state.next;
  return true;
}

bool RouteStorageMonitorV1::Receiver::cover(
    const std::filesystem::path& path,const ems::Gro2PrefixCutV1& cut) {
  if (!coverage_) return true;
  auto& state=*coverage_;
  if (!connected() || state.path()!=path || !state.accepts(cut)) return false;
  const auto started=now_ns();
  const auto request=packet(state.next,cut);
  if (::send(state.socket,request.data(),request.size(),MSG_DONTWAIT)!=64) return false;
  // A veto always wins over a simultaneous registration acknowledgement.
  pollfd events[]={{socket_,POLLIN,0},{state.socket,POLLIN,0}};
  std::array<std::uint8_t,65> reply{};
  if (::poll(events,2,static_cast<int>(timeout_ns_/1000000))!=1 ||
      events[0].revents || events[1].revents!=POLLIN ||
      ::recv(state.socket,reply.data(),reply.size(),MSG_DONTWAIT)!=64 ||
      std::memcmp(request.data(),reply.data(),request.size()) || !connected()) return false;
  const auto finished=now_ns();
  if (finished<started || finished-started>=timeout_ns_) return false;
  ++state.next;
  return true;
}

RouteStorageMonitorV1::Channel RouteStorageMonitorV1::create(
    const RouteStartPermitV1& permit,std::chrono::milliseconds timeout) {
  if (timeout.count()<0 || timeout.count()>std::numeric_limits<std::int64_t>::max()/1000000)
    return {};
  if (runtime::HotPathIoScopeV1::active() || !permit.serial || !permit.file.inode ||
      !permit.path.is_absolute() || permit.path.lexically_normal()!=permit.path ||
      permit.path.native().find(char{})!=std::string::npos) return {};
  Channel pair{std::unique_ptr<Reporter>(new Reporter),
               std::unique_ptr<Receiver>(new Receiver(permit))};
  auto& writer=*pair.reporter;
  auto& reader=*pair.receiver;
  // Separate opens are essential. A duplicated descriptor would share
  // one flock owner across fork and could release an in-flight fence.
  constexpr int flags=O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK;
  writer.fence_=::open(permit.path.c_str(),flags);
  reader.fence_=::open(permit.path.c_str(),flags);
  if (!current(writer.fence_,permit,48) || !current(reader.fence_,permit,48)) return {};
  int endpoints[2];
  if (::socketpair(AF_UNIX,SOCK_STREAM,0,endpoints)!=0) return {};
  writer.socket_=endpoints[0];
  reader.socket_=endpoints[1];
  if (::fcntl(writer.socket_,F_SETFD,FD_CLOEXEC)<0 ||
      ::fcntl(reader.socket_,F_SETFD,FD_CLOEXEC)<0) return {};
  // Separate datagrams keep queued pulses from masking a shutdown.
  if (timeout.count()) {
    if (::socketpair(AF_UNIX,SOCK_DGRAM,0,endpoints)!=0) return {};
    writer.pulse_=endpoints[0];
    reader.pulse_=endpoints[1];
    if (::fcntl(writer.pulse_,F_SETFD,FD_CLOEXEC)<0 ||
        ::fcntl(reader.pulse_,F_SETFD,FD_CLOEXEC)<0) return {};
    reader.timeout_ns_=writer.timeout_ns_=timeout.count()*1000000;
    reader.last_ns_=writer.last_ns_=now_ns();
  }
  reader.owner_=::getpid();
  return pair;
}

RouteStorageMonitorV1::Reporter::~Reporter() { close_pair(fence_,socket_); if (pulse_>=0) ::close(pulse_); }
RouteStorageMonitorV1::Receiver::~Receiver() { close_pair(fence_,socket_); if (pulse_>=0) ::close(pulse_); }

bool RouteStorageMonitorV1::Reporter::wait_for_request(std::chrono::milliseconds maximum) noexcept {
  if (!coverage_ || !coverage_->reply_ms || !watch_ || sent_ || maximum.count()<0 ||
      maximum.count()>coverage_->reply_ms || runtime::HotPathIoScopeV1::active() || !live())
    return false;
  pollfd event{coverage_->socket,POLLIN,0};
  const auto n=::poll(&event,1,static_cast<int>(maximum.count()));
  return n==0 || (n==1 && event.revents==POLLIN);
}

bool RouteStorageMonitorV1::Reporter::renew() noexcept {
  if (sent_ || pulse_<0 || runtime::HotPathIoScopeV1::active()) return false;
  if (coverage_) {
    try {
      if (!inspect()) {
        (void)report();
        return false;
      }
    } catch (...) {
      (void)report();
      return false;
    }
  }
  const auto stamp=now_ns();
  if (stamp>=last_ns_ && stamp-last_ns_<timeout_ns_) {
    // Bound the number of messages even if the provider checks in a tight loop.
    if (stamp-last_ns_<timeout_ns_/4) return true;
    if (::send(pulse_,&stamp,sizeof stamp,MSG_DONTWAIT)==sizeof stamp) {
      last_ns_=stamp;
      return true;
    }
  }
  (void)report();
  return false;
}

bool RouteStorageMonitorV1::Reporter::report() noexcept {
  if (runtime::HotPathIoScopeV1::active()) return false;
  const bool drained=!coverage_ || !coverage_->gate || coverage_->gate->revoke();
  // Make the veto visible before trying the lock. No successful ack may
  // return while a publisher which saw a quiet socket is still in flight.
  if (!sent_ && ::shutdown(socket_,SHUT_WR)!=0) return false;
  sent_=true;
  if (!drained || ::flock(fence_,LOCK_EX|LOCK_NB)!=0) return false;
  return ::flock(fence_,LOCK_UN)==0;
}

bool RouteStorageMonitorV1::Receiver::matches(const RouteStartPermitV1& permit) const noexcept {
  return owner_==::getpid() && permit.path==permit_.path && permit.serial==permit_.serial &&
         permit.file.device==permit_.file.device && permit.file.inode==permit_.file.inode &&
         permit.approved_witness==permit_.approved_witness;
}

bool RouteStorageMonitorV1::Receiver::connected() noexcept {
  if (owner_!=::getpid() || runtime::HotPathIoScopeV1::active()) return false;
  if (coverage_ && coverage_->gate && coverage_->gate->vetoed()) return false;
  if (pulse_>=0) {
    std::lock_guard guard(pulses_);
    // Use send times, never the time a queued
    // datagram was dequeued. Reject gaps even after the provider resumes.
    for (unsigned i=0;;++i) {
      if (i==16) return false;
      std::int64_t stamp{};
      const auto n=::recv(pulse_,&stamp,sizeof stamp,MSG_DONTWAIT);
      if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) break;
      if (n!=sizeof stamp || stamp<=last_ns_ || stamp-last_ns_>=timeout_ns_ ||
          stamp>now_ns()) return false;
      last_ns_=stamp;
    }
    const auto now=now_ns();
    if (now<last_ns_ || now-last_ns_>=timeout_ns_) return false;
  }
  pollfd check{socket_,POLLIN,0};
  return socket_>=0 && ::poll(&check,1,0)==0;
}

bool RouteStorageMonitorV1::Receiver::confirm_coverage() noexcept {
  if (!coverage_ || !coverage_->reply_ms) return true;
  // One serialized storage worker owns registration and publication. Both
  // endpoints advance the ordinal only for an exact, ordered exchange.
  auto& state=*coverage_;
  if (state.next<2 || state.checks==UINT64_MAX || !connected()) return false;
  const auto started=now_ns();
  const auto request=challenge(state.next,state.checks+1);
  if (::send(state.socket,request.data(),sizeof request,MSG_DONTWAIT)!=sizeof request)
    return false;
  std::array<std::uint8_t,sizeof(Check)+1> reply{};
  pollfd events[]={{socket_,POLLIN,0},{state.socket,POLLIN,0}};
  if (::poll(events,2,state.reply_ms)!=1 || events[0].revents || events[1].revents!=POLLIN ||
      ::recv(state.socket,reply.data(),reply.size(),MSG_DONTWAIT)!=sizeof request ||
      std::memcmp(request.data(),reply.data(),sizeof request)) return false;
  const auto finished=now_ns();
  if (finished<started || finished-started>=state.reply_ms*1000000LL) return false;
  ++state.checks;
  return true;
}

bool RouteStorageMonitorV1::Receiver::acquire(const ems::Gro2PayloadWatchV1* local) noexcept {
  if (owner_!=::getpid() || runtime::HotPathIoScopeV1::active() ||
      !confirm_coverage() || ::flock(fence_,LOCK_SH|LOCK_NB)!=0) return false;
  if (current(fence_,permit_,49) && connected()) {
    if (!requires_local_watch()) return true;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    using Pause=detail::AdmissionPause;
    if (detail::admission_pause.load()==Pause::Requested) {
      detail::admission_pause.store(Pause::Entered);
      while (detail::admission_pause.load()==Pause::Entered) std::this_thread::yield();
    }
#endif
    // The provider may have stopped polling after its reply. Recheck the
    // owner's separate queue without consuming any pending event. This
    // cannot detect silent media errors or authorize skipping a read.
    if (local && local->unchanged() && coverage_->gate &&
        coverage_->gate->enter(coverage_->checks)) return true;
  }
  // Failed admission never owns an in-flight publication.
  (void)::flock(fence_,LOCK_UN);
  return false;
}
bool RouteStorageMonitorV1::Receiver::release() noexcept {
  const bool left=!coverage_ || !coverage_->reply_ms ||
      (coverage_->gate && coverage_->gate->leave(coverage_->checks));
  return ::flock(fence_,LOCK_UN)==0 && left;
}
} // namespace gtrader::execution_projection

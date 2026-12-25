#include "memory_business_internal.hpp"
#include <gtrader/execution_projection/memory_archive_relay_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <algorithm>
#include <cerrno>
#include <thread>
#include <utility>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <unistd.h>

namespace gtrader::execution_projection {
namespace {
using Status=runtime::StreamMessageStatusV1;
using Clock=std::chrono::steady_clock;
constexpr std::size_t chunk=60*1024;
constexpr std::uint64_t data_frame=1,seal_frame=2;
bool pending(Status s) { return s==Status::Pending || s==Status::WouldBlock; }

bool transmit(runtime::AuthenticatedTcpSenderV1& port,const runtime::RuntimeMessageViewV1& message,
              Clock::time_point deadline) noexcept {
  if (Clock::now()>=deadline || port.queue_send(message)!=Status::Queued) return false;
  while (Clock::now()<deadline) {
    const auto status=port.poll_send();
    if (status==Status::Sent) return true;
    if (!pending(status)) return false;
    std::this_thread::sleep_for(std::chrono::microseconds{50});
  }
  return false;
}
}
bool MemoryArchiveRelayV1::send(std::span<const std::uint8_t> bytes,U type) noexcept {
  if (closed_ || Clock::now()>=deadline_ || offset_==UINT64_MAX || sequence_==UINT64_MAX)
    return false;
  const runtime::EventEnvelopeV1 event{offset_+1,scope_.tenant,scope_.partition,
      scope_.generation,sequence_,scope_.revision,type,1};
  if (!transmit(sender_,{event,kind,bytes},deadline_)) return false;
  ++sequence_;
  return true;
}

ssize_t MemoryArchiveRelayV1::forward(void* self,int fd,const std::uint8_t* bytes,
                                      std::size_t size) noexcept {
  auto& relay=*static_cast<MemoryArchiveRelayV1*>(self);
  if (relay.closed_ || runtime::HotPathIoScopeV1::active() || Clock::now()>=relay.deadline_) {
    errno=EIO;
    return -1;
  }
  const auto written=::write(fd,bytes,std::min(size,chunk));
  if (written<=0) return written;
  const auto n=std::size_t(written);
  if (n>=UINT64_MAX-relay.offset_ || !relay.send({bytes,n},data_frame)) {
    relay.closed_=true;
    // Never retry the local write after an uncertain transport result.
    errno=EIO;
    return -1;
  }
  relay.offset_+=n;
  return written;
}

bool MemoryArchiveRelayV1::finish(const runtime::ReplaySealV1& seal) noexcept {
  if (runtime::HotPathIoScopeV1::active() || closed_) return false;
  if (seal.manifest!=business::manifest(scope_) || seal.cut.scope!=scope_ ||
      !seal.cut.attempted || seal.cut.first_loss || !offset_ ||
      seal.file.length!=offset_ || seal.file.file_size!=offset_) {
    closed_=true;
    return false;
  }
  std::span<std::uint8_t> out=challenge_;
  for (auto v:{offset_,seal.cut.attempted,seal.file.crc32}) runtime::detail::put_be(out,v);
  // Bind the two independent sessions even when retrying identical bytes.
  awaiting_=::getentropy(out.data(),out.size())==0 && send(challenge_,seal_frame);
  closed_=true;
  if (awaiting_) sent_=seal;
  return awaiting_;
}

std::optional<runtime::ReplaySealV1> MemoryArchiveRelayV1::receipt(
    runtime::AuthenticatedTcpReceiverV1& reply) noexcept {
  if (runtime::HotPathIoScopeV1::active() || !std::exchange(awaiting_,false)) return {};
  while (Clock::now()<deadline_) {
    auto frame=reply.poll_receive();
    if (pending(frame.status)) {
      std::this_thread::sleep_for(std::chrono::microseconds{50});
      continue;
    }
    if (frame.status!=Status::Message) return {};
    const auto& e=frame.message.envelope;
    auto bytes=frame.message.payload;
    if (frame.message.kind!=receipt_kind || !e.valid() || e.event_id!=offset_+1 ||
        e.tenant_id!=scope_.tenant || e.partition_key!=scope_.partition ||
        e.producer_id!=scope_.generation || e.producer_sequence!=sequence_-1 ||
        e.correlation_id!=scope_.revision || e.causation_id!=seal_frame ||
        bytes.size()!=challenge_.size()+16 ||
        !std::ranges::equal(bytes.first(challenge_.size()),challenge_)) return {};
    bytes=bytes.subspan(challenge_.size());
    auto remote=sent_;
    remote.file.device=runtime::detail::take_be<U>(bytes);
    remote.file.inode=runtime::detail::take_be<U>(bytes);
    if (!reply.release_received()) return {};
    return remote;
  }
  return {};
}

namespace {
using Base=MemoryArchiveRelayV1::Base;
bool valid_base(const Base& b,runtime::ReplayScopeV1 scope) {
  const auto& s=b.seal;
  return s.manifest==business::manifest(scope) && s.cut.scope==scope &&
      s.cut.attempted && !s.cut.first_loss && s.file.length &&
      s.file.length==s.file.file_size && runtime::verified_file_cut_v1(b.path)==s.file;
}
struct Input {
  int fd;
  explicit Input(const Base& b):fd(::open(b.path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK)) {}
  ~Input() { if (fd>=0) ::close(fd); }
  bool matches(const Base& b) const {
    struct stat st{};
    return fd>=0 && !::fstat(fd,&st) && S_ISREG(st.st_mode) &&
        std::uint64_t(st.st_dev)==b.seal.file.device && std::uint64_t(st.st_ino)==b.seal.file.inode &&
        std::uint64_t(st.st_size)==b.seal.file.length;
  }
};
}
std::optional<MemoryArchiveRelayV1::U> MemoryArchiveRelayV1::send_suffix(
    const Base& prior,const Base& final) {
  if (runtime::HotPathIoScopeV1::active() || closed_ || offset_ || Clock::now()>=deadline_ ||
      prior.seal.cut.attempted>=final.seal.cut.attempted ||
      prior.seal.file.length>=final.seal.file.length ||
      !valid_base(prior,scope_) || !valid_base(final,scope_)) return {};
  Input old(prior),full(final);
  if (!old.matches(prior) || !full.matches(final)) return {};
  std::array<std::uint8_t,chunk> bytes,expected;
  const U start=prior.seal.file.length;
  for (U pos=0;pos<start;) {
    const auto n=std::min<U>(chunk,start-pos);
    if (Clock::now()>=deadline_ || ::read(old.fd,expected.data(),n)!=ssize_t(n) ||
        ::read(full.fd,bytes.data(),n)!=ssize_t(n) ||
        !std::equal(bytes.begin(),bytes.begin()+n,expected.begin())) return {};
    pos+=n;
  }
  offset_=start;
  while (offset_<final.seal.file.length) {
    const auto n=std::min<U>(chunk,final.seal.file.length-offset_);
    if (::read(full.fd,bytes.data(),n)!=ssize_t(n) || !send({bytes.data(),n},data_frame)) {
      closed_=true;
      return {};
    }
    offset_+=n;
  }
  if (!valid_base(prior,scope_) || !valid_base(final,scope_)) {
    closed_=true;
    return {};
  }
  if (!finish(final.seal)) return {};
  return offset_-start;
}

template<class Validate>
std::optional<runtime::ReplaySealV1> MemoryArchiveRelayV1::receive_impl(
    runtime::AuthenticatedTcpReceiverV1& receiver,const BusinessGroupConfigV1& config,
    const std::filesystem::path& path,U budget,Deadline deadline,
    runtime::AuthenticatedTcpSenderV1* return_channel,Validate validate,const Base* prior) try {
  const auto scope=config.group;
  if (runtime::HotPathIoScopeV1::active() || !budget || !business::manifest(scope).valid() ||
      path.native().find('\0')!=std::string::npos || Clock::now()>=deadline) return {};
  struct Destination {
    int fd;
    ~Destination() { if (fd>=0) ::close(fd); }
  };
  const auto parent=path.has_parent_path() ? path.parent_path() : std::filesystem::path{"."};
  Destination directory{::open(parent.c_str(),O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW)};
  if (directory.fd<0) return {};
  Destination file{::openat(directory.fd,path.filename().c_str(),
      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600)};
  if (file.fd<0) return {};
  U offset=0,sequence=1;
  if (prior) {
    if (prior->seal.file.length>=budget || !valid_base(*prior,scope)) return {};
    Input input(*prior);
    if (!input.matches(*prior)) return {};
    std::array<std::uint8_t,chunk> block;
    while (offset<prior->seal.file.length) {
      const auto n=std::min<U>(chunk,prior->seal.file.length-offset);
      if (Clock::now()>=deadline || ::read(input.fd,block.data(),n)!=ssize_t(n) ||
          runtime::journal_commit_bytes_v1(file.fd,{block.data(),n})!=runtime::JournalCommitStatusV1::Durable)
        return {};
      offset+=n;
    }
    if (!valid_base(*prior,scope)) return {};
  }
  while (Clock::now()<deadline) {
    auto frame=receiver.poll_receive();
    if (pending(frame.status)) {
      std::this_thread::sleep_for(std::chrono::microseconds{50});
      continue;
    }
    if (frame.status!=Status::Message) return {};
    const auto& e=frame.message.envelope;
    auto bytes=frame.message.payload;
    if (frame.message.kind!=kind || !e.valid() || e.tenant_id!=scope.tenant ||
        e.partition_key!=scope.partition || e.producer_id!=scope.generation ||
        e.correlation_id!=scope.revision || e.event_id!=offset+1 ||
        e.producer_sequence!=sequence++ || bytes.empty()) return {};
    if (e.causation_id==data_frame) {
      if (bytes.size()>chunk || bytes.size()>budget-offset || bytes.size()>=UINT64_MAX-offset ||
          runtime::journal_commit_bytes_v1(file.fd,bytes)!=runtime::JournalCommitStatusV1::Durable)
        return {};
      offset+=bytes.size();
      if (!receiver.release_received()) return {};
      continue;
    }
    if (e.causation_id!=seal_frame || bytes.size()!=40 || !offset ||
        runtime::detail::take_be<U>(bytes)!=offset) return {};
    const auto rows=runtime::detail::take_be<U>(bytes);
    const auto crc=runtime::detail::take_be<U>(bytes);
    std::array<std::uint8_t,56> reply{};
    std::ranges::copy(frame.message.payload,reply.begin());
    const auto envelope=e;
    if (!rows || (prior && (rows<=prior->seal.cut.attempted || offset<=prior->seal.file.length)) ||
        !receiver.release_received()) return {};
    struct stat st{};
    if (::fstat(file.fd,&st) || !S_ISREG(st.st_mode) || st.st_nlink!=1 ||
        ::close(std::exchange(file.fd,-1)) || ::fsync(directory.fd)) return {};
    runtime::VerifiedFileCutOptionsV1 options{};
    options.expected_identity_and_size=std::array<U,3>{U(st.st_dev),U(st.st_ino),offset};
    const auto local=runtime::verified_file_cut_v1(path,options);
    if (!local || local->crc32!=crc) return {};
    runtime::ReplaySealV1 seal{business::manifest(scope),{scope,rows,0},*local};
    if (!validate(seal) || runtime::verified_file_cut_v1(path,options)!=local) return {};
    if (return_channel) {
      auto out=std::span{reply}.subspan(40);
      runtime::detail::put_be(out,local->device);
      runtime::detail::put_be(out,local->inode);
      // Losing the reply cannot invalidate the already verified local copy.
      (void)transmit(*return_channel,{envelope,receipt_kind,reply},deadline);
    }
    return seal;
  }
  return {};
} catch (const std::bad_alloc&) { return {}; }

std::optional<runtime::ReplaySealV1> MemoryArchiveRelayV1::receive(
    runtime::AuthenticatedTcpReceiverV1& receiver,const BusinessGroupConfigV1& config,
    const std::filesystem::path& path,U budget,Deadline deadline,
    runtime::AuthenticatedTcpSenderV1* return_channel,
    const MemoryBusinessGroupV1::Replay::BudgetPool* pool) {
  return receive_impl(receiver,config,path,budget,deadline,return_channel,[&](const auto& seal) {
    return MemoryBusinessGroupV1::Replay::open(config,path,seal,pool);
  });
}

std::optional<MemoryArchiveRelayV1::Snapshot> MemoryArchiveRelayV1::receive_snapshot(
    runtime::AuthenticatedTcpReceiverV1& receiver,const BusinessGroupConfigV1& config,
    const std::filesystem::path& path,U budget,Deadline deadline,
    runtime::AuthenticatedTcpSenderV1* return_channel,
    const MemoryBusinessGroupV1::Replay::BudgetPool* pool) {
  std::unique_ptr<MemoryBusinessGroupV1::Replay> image;
  const auto seal=receive_impl(receiver,config,path,budget,deadline,return_channel,[&](const auto& cut) {
    image=MemoryBusinessGroupV1::Replay::open(config,path,cut,pool);
    if (!image) return false;
    image->advance(UINT64_MAX);
    return image->complete();
  });
  if (!seal) return {};
  return Snapshot{*seal,std::move(image)};
}

std::optional<MemoryArchiveRelayV1::Reports> MemoryArchiveRelayV1::receive_reports(
    runtime::AuthenticatedTcpReceiverV1& receiver,const BusinessGroupConfigV1& config,
    std::unique_ptr<MemoryBusinessGroupV1::Replay> snapshot,const std::filesystem::path& path,
    const std::filesystem::path& next,U budget,Deadline deadline,
    runtime::AuthenticatedTcpSenderV1* return_channel,const Base* prior) {
  if (!snapshot || !snapshot->can_resume(config) || next.empty() || next==path) return {};
  std::unique_ptr<MemoryBusinessGroupV1> group;
  const auto seal=receive_impl(receiver,config,path,budget,deadline,return_channel,[&](const auto& cut) {
    group=MemoryBusinessGroupV1::Replay::resume_reports(std::move(snapshot),path,cut,next);
    return bool(group);
  },prior);
  if (!seal) return {};
  return Reports{*seal,std::move(group)};
}
}

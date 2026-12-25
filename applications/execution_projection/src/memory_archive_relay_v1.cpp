#include "memory_business_internal.hpp"
#include <gtrader/execution_projection/memory_archive_relay_v1.hpp>
#include <gtrader/runtime/detail/message_byte_order_v1.hpp>
#include <algorithm>
#include <cerrno>
#include <thread>
#include <utility>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::execution_projection {
namespace {
using Status=runtime::StreamMessageStatusV1;
using Clock=std::chrono::steady_clock;
constexpr std::size_t chunk=60*1024;
constexpr std::uint64_t data_frame=1,seal_frame=2;
bool pending(Status s) { return s==Status::Pending || s==Status::WouldBlock; }
}
bool MemoryArchiveRelayV1::send(std::span<const std::uint8_t> bytes,U type) noexcept {
  if (closed_ || Clock::now()>=deadline_ || offset_==UINT64_MAX || sequence_==UINT64_MAX)
    return false;
  const runtime::EventEnvelopeV1 event{offset_+1,scope_.tenant,scope_.partition,
      scope_.generation,sequence_,scope_.revision,type,1};
  if (sender_.queue_send({event,kind,bytes})!=Status::Queued) return false;
  while (Clock::now()<deadline_) {
    const auto status=sender_.poll_send();
    if (status==Status::Sent) { ++sequence_; return true; }
    if (!pending(status)) return false;
    std::this_thread::sleep_for(std::chrono::microseconds{50});
  }
  return false;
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
  std::array<std::uint8_t,24> end{};
  std::span<std::uint8_t> out=end;
  for (auto v:{offset_,seal.cut.attempted,seal.file.crc32}) runtime::detail::put_be(out,v);
  const bool ok=send(end,seal_frame);
  closed_=true;
  return ok;
}

std::optional<runtime::ReplaySealV1> MemoryArchiveRelayV1::receive(
    runtime::AuthenticatedTcpReceiverV1& receiver,const BusinessGroupConfigV1& config,
    const std::filesystem::path& path,U budget,Deadline deadline) try {
  const auto scope=config.group;
  if (runtime::HotPathIoScopeV1::active() || !budget || !business::manifest(scope).valid() ||
      path.native().find('\0')!=std::string::npos || Clock::now()>=deadline) return {};
  struct Destination {
    int fd;
    ~Destination() { if (fd>=0) ::close(fd); }
  } file{::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600)};
  if (file.fd<0) return {};
  U offset=0,sequence=1;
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
    if (e.causation_id!=seal_frame || bytes.size()!=24 || !offset ||
        runtime::detail::take_be<U>(bytes)!=offset) return {};
    const auto rows=runtime::detail::take_be<U>(bytes);
    const auto crc=runtime::detail::take_be<U>(bytes);
    if (!rows || !receiver.release_received()) return {};
    struct stat st{};
    if (::fstat(file.fd,&st) || !S_ISREG(st.st_mode) || st.st_nlink!=1 ||
        ::close(std::exchange(file.fd,-1))) return {};
    runtime::VerifiedFileCutOptionsV1 options{};
    options.expected_identity_and_size=std::array<U,3>{U(st.st_dev),U(st.st_ino),offset};
    const auto local=runtime::verified_file_cut_v1(path,options);
    if (!local || local->crc32!=crc) return {};
    runtime::ReplaySealV1 seal{business::manifest(scope),{scope,rows,0},*local};
    if (!MemoryBusinessGroupV1::Replay::open(config,path,seal)) return {};
    return seal;
  }
  return {};
} catch (const std::bad_alloc&) { return {}; }
}

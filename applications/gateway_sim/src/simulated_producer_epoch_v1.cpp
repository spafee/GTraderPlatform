#include <gtrader/gateway_sim/simulated_producer_epoch_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace gtrader::gateway_sim {
namespace {
constexpr std::size_t kFrame=90;
constexpr std::uint32_t kMarker=0x434f4d54;
using Bytes=std::vector<std::uint8_t>;

void put(Bytes& out,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& in,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i)
    value=(value<<8)|in[at+static_cast<std::size_t>(i)];
  return value;
}
std::uint32_t crc(const std::uint8_t* data,std::size_t size) {
  std::uint32_t result=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    result^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(result&1U);
      result=(result>>1U)^(0xedb88320U&mask);
    }
  }
  return ~result;
}
bool named_file(int fd,const std::filesystem::path& path,struct stat& info) {
  struct stat named{};
  return ::fstat(fd,&info)==0 && ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(info.st_mode) && S_ISREG(named.st_mode) &&
         info.st_dev==named.st_dev && info.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool ok=::fsync(fd)==0;
  ::close(fd);
  return ok;
}
bool write_all(int fd,const Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::write(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool read_all(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::read(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool read_at(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::pread(fd,bytes.data()+at,bytes.size()-at,
                         static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
auto key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}
} // namespace

SimulatedProducerEpochV1::SimulatedProducerEpochV1(
    std::filesystem::path path,execution::ExecutionIngressJournal& source,
    const execution_flow::DurableIngressSourceRegistry& registry,
    SimulatedProducerOpenModeV1 mode)
    : path_(std::move(path)),source_(source),registry_(registry) {
  if (!path_.is_absolute() || path_.lexically_normal()!=path_) {
    status_=SimulatedProducerStatusV1::Corrupt;
    return;
  }
  const int flags=O_RDWR|O_NOFOLLOW|O_CLOEXEC|
      (mode==SimulatedProducerOpenModeV1::CreateIfMissing ? O_CREAT : 0);
  descriptor_=::open(path_.c_str(),flags,S_IRUSR|S_IWUSR);
  if (descriptor_<0) {
    status_=(errno==ENOENT ? SimulatedProducerStatusV1::Missing
                           : SimulatedProducerStatusV1::IoError);
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=(errno==EWOULDBLOCK ? SimulatedProducerStatusV1::WriterBusy
                                : SimulatedProducerStatusV1::IoError);
    return;
  }
  struct stat info{};
  if (!named_file(descriptor_,path_,info)) {
    status_=SimulatedProducerStatusV1::Corrupt;
    return;
  }
  file_device_=static_cast<std::uint64_t>(info.st_dev);
  file_inode_=static_cast<std::uint64_t>(info.st_ino);
  recover();
}

SimulatedProducerEpochV1::~SimulatedProducerEpochV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

bool SimulatedProducerEpochV1::file_matches() const noexcept {
  if (descriptor_<0) return false;
  struct stat info{};
  return named_file(descriptor_,path_,info) &&
         static_cast<std::uint64_t>(info.st_dev)==file_device_ &&
         static_cast<std::uint64_t>(info.st_ino)==file_inode_;
}

bool SimulatedProducerEpochV1::source_matches() const noexcept {
  if (!source_.healthy() || !source_.path_identity_matches() ||
      !registry_.path_identity_matches()) return false;
  const auto identity=source_.file_identity();
  if (!identity) return false;
  return std::count_if(registry_.sources().begin(),registry_.sources().end(),
      [&](const auto& entry) {
        return key(entry.stream)==key(source_.stream()) &&
               entry.path==source_.path() &&
               entry.device==identity->device &&
               entry.inode==identity->inode;
      })==1;
}

void SimulatedProducerEpochV1::recover() {
  struct stat info{};
  if (!file_matches() || ::fstat(descriptor_,&info)!=0) {
    status_=SimulatedProducerStatusV1::Corrupt;
    return;
  }
  if (info.st_size==0) {
    status_=source_matches() ? SimulatedProducerStatusV1::Open
                             : SimulatedProducerStatusV1::SourceUnavailable;
    return;
  }
  if (info.st_size!=static_cast<off_t>(kFrame) ||
      ::lseek(descriptor_,0,SEEK_SET)!=0) {
    status_=SimulatedProducerStatusV1::Corrupt;
    return;
  }
  Bytes bytes(kFrame);
  if (!read_all(descriptor_,bytes) || !file_matches() ||
      bytes[0]!='G' || bytes[1]!='T' || bytes[2]!='P' || bytes[3]!='1' ||
      get(bytes,4,4)!=kFrame || get(bytes,8,2)!=1 ||
      get(bytes,kFrame-4,4)!=kMarker ||
      get(bytes,kFrame-8,4)!=crc(bytes.data(),kFrame-8)) {
    status_=SimulatedProducerStatusV1::Corrupt;
    return;
  }
  const execution::IngressStreamV1 stream{
      get(bytes,10,8),get(bytes,18,8),get(bytes,26,8),get(bytes,34,8)};
  wal_device_=get(bytes,42,8);
  wal_inode_=get(bytes,50,8);
  terminal_sequence_=get(bytes,58,8);
  candidate_device_=get(bytes,66,8);
  candidate_inode_=get(bytes,74,8);
  if (key(stream)!=key(source_.stream()) || !wal_device_ || !wal_inode_ ||
      !candidate_device_ || !candidate_inode_) {
    status_=SimulatedProducerStatusV1::Corrupt;
    return;
  }
  status_=SimulatedProducerStatusV1::Closed;
}

bool SimulatedProducerEpochV1::can_send() {
  if (status_!=SimulatedProducerStatusV1::Open) return false;
  if (!file_matches() || !source_matches()) {
    status_=SimulatedProducerStatusV1::SourceUnavailable;
    return false;
  }
  return true;
}

execution::IngressAppendResult SimulatedProducerEpochV1::send_trade(
    const execution::TradeReportV1& report) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  return can_send() ? source_.append(report) : execution::IngressAppendResult{};
}
execution::IngressAppendResult SimulatedProducerEpochV1::send_non_economic(
    const runtime::EventEnvelopeV1& envelope) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  return can_send() ? source_.append_non_economic(envelope)
                    : execution::IngressAppendResult{};
}
execution::IngressAppendResult SimulatedProducerEpochV1::send_cancel_confirmed(
    const contracts::ExternalCancelConfirmedV1& fact) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  return can_send() ? source_.append_cancel_confirmed(fact)
                    : execution::IngressAppendResult{};
}
execution::IngressAppendResult SimulatedProducerEpochV1::send_raw_correction(
    const execution::ExecutionCorrectionV2& correction) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  return can_send() ? source_.commit_raw_correction(correction)
                    : execution::IngressAppendResult{};
}

bool SimulatedProducerEpochV1::close(
    const SimulatedTerminalCandidateV1& candidate,std::function<int(int)> sync) {
  runtime::RetirementPublicationFenceV1 publication_guard(owner_pid_);
  if (!can_send() || !candidate.matches(source_,registry_)) return false;
  const auto identity=source_.file_identity();
  if (!identity || candidate.wal_identity()!=
      std::pair{identity->device,identity->inode} ||
      key(candidate.stream())!=key(source_.stream())) return false;
  Bytes bytes{'G','T','P','1'};
  put(bytes,kFrame,4); put(bytes,1,2);
  put(bytes,source_.stream().tenant_id,8);
  put(bytes,source_.stream().producer_id,8);
  put(bytes,source_.stream().partition_key,8);
  put(bytes,source_.stream().epoch,8);
  put(bytes,identity->device,8); put(bytes,identity->inode,8);
  put(bytes,candidate.terminal_sequence(),8);
  put(bytes,candidate.file_identity().first,8);
  put(bytes,candidate.file_identity().second,8);
  put(bytes,crc(bytes.data(),bytes.size()),4); put(bytes,kMarker,4);
  if (bytes.size()!=kFrame || !file_matches() ||
      ::lseek(descriptor_,0,SEEK_SET)!=0 || !write_all(descriptor_,bytes) ||
      (sync && sync(descriptor_)!=0) || ::fsync(descriptor_)!=0 ||
      !file_matches() || !sync_parent(path_)) {
    status_=SimulatedProducerStatusV1::IoError;
    return false;
  }
  wal_device_=identity->device;
  wal_inode_=identity->inode;
  terminal_sequence_=candidate.terminal_sequence();
  candidate_device_=candidate.file_identity().first;
  candidate_inode_=candidate.file_identity().second;
  status_=SimulatedProducerStatusV1::Closed;
  // A direct Ingress bypass can advance the WAL while the close frame syncs.
  // The frame still closes this adapter; its terminal claim then fails closed.
  return closed_and_matches(candidate);
}

bool SimulatedProducerEpochV1::closed_and_matches(
    const SimulatedTerminalCandidateV1& candidate) const {
  const auto identity=source_.file_identity();
  if (status_!=SimulatedProducerStatusV1::Closed || !file_matches() ||
      !identity || identity->device!=wal_device_ ||
      identity->inode!=wal_inode_ ||
      candidate.terminal_sequence()!=terminal_sequence_ ||
      candidate.file_identity()!=
          std::pair{candidate_device_,candidate_inode_} ||
      candidate.wal_identity()!=std::pair{wal_device_,wal_inode_} ||
      key(candidate.stream())!=key(source_.stream())) return false;
  const auto record_matches=[&]() {
    struct stat before{},after{};
    if (::fstat(descriptor_,&before)!=0 ||
        before.st_size!=static_cast<off_t>(kFrame) ||
        !file_matches()) return false;
    Bytes bytes(kFrame);
    if (!read_at(descriptor_,bytes) || ::fstat(descriptor_,&after)!=0 ||
        before.st_size!=after.st_size ||
#ifdef __APPLE__
        before.st_mtimespec.tv_sec!=after.st_mtimespec.tv_sec ||
        before.st_mtimespec.tv_nsec!=after.st_mtimespec.tv_nsec ||
        before.st_ctimespec.tv_sec!=after.st_ctimespec.tv_sec ||
        before.st_ctimespec.tv_nsec!=after.st_ctimespec.tv_nsec ||
#else
        before.st_mtim.tv_sec!=after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec!=after.st_mtim.tv_nsec ||
        before.st_ctim.tv_sec!=after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec!=after.st_ctim.tv_nsec ||
#endif
        !file_matches() || bytes[0]!='G' || bytes[1]!='T' ||
        bytes[2]!='P' || bytes[3]!='1' || get(bytes,4,4)!=kFrame ||
        get(bytes,8,2)!=1 || get(bytes,kFrame-4,4)!=kMarker ||
        get(bytes,kFrame-8,4)!=crc(bytes.data(),kFrame-8)) return false;
    const execution::IngressStreamV1 stream{
        get(bytes,10,8),get(bytes,18,8),get(bytes,26,8),get(bytes,34,8)};
    return key(stream)==key(source_.stream()) &&
        get(bytes,42,8)==wal_device_ && get(bytes,50,8)==wal_inode_ &&
        get(bytes,58,8)==terminal_sequence_ &&
        get(bytes,66,8)==candidate_device_ &&
        get(bytes,74,8)==candidate_inode_;
  };
  return record_matches() && candidate.matches(source_,registry_) &&
      record_matches();
}

} // namespace gtrader::gateway_sim

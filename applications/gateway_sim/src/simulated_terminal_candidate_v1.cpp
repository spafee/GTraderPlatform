#include <gtrader/gateway_sim/simulated_terminal_candidate_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace gtrader::gateway_sim {
namespace {
constexpr std::size_t kFrame=74;
constexpr std::uint32_t kMarker=0x434f4d54;
using Bytes=std::vector<std::uint8_t>;

void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    bytes.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& bytes,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i)
    value=(value<<8)|bytes[at+static_cast<std::size_t>(i)];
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
bool same_file(int fd,const std::filesystem::path& path,struct stat& info) {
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
auto key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}
bool registered(const execution::ExecutionIngressJournal& source,
                const execution_flow::DurableIngressSourceRegistry& registry,
                std::uint64_t device,std::uint64_t inode) {
  if (!registry.path_identity_matches() || !source.healthy() ||
      !source.path_identity_matches()) return false;
  const auto identity=source.file_identity();
  if (!identity || identity->device!=device || identity->inode!=inode)
    return false;
  return std::count_if(registry.sources().begin(),registry.sources().end(),
      [&](const auto& entry) {
        return key(entry.stream)==key(source.stream()) &&
               entry.path==source.path() && entry.device==device &&
               entry.inode==inode;
      })==1;
}
Bytes encode(const execution::IngressStreamV1& stream,
             std::uint64_t device,std::uint64_t inode,
             std::uint64_t terminal) {
  Bytes bytes{'G','T','T','1'};
  put(bytes,kFrame,4); put(bytes,1,2);
  put(bytes,stream.tenant_id,8); put(bytes,stream.producer_id,8);
  put(bytes,stream.partition_key,8); put(bytes,stream.epoch,8);
  put(bytes,device,8); put(bytes,inode,8); put(bytes,terminal,8);
  put(bytes,crc(bytes.data(),bytes.size()),4); put(bytes,kMarker,4);
  return bytes;
}
} // namespace

std::optional<SimulatedTerminalCandidateV1>
SimulatedTerminalCandidateV1::publish(
    const std::filesystem::path& path,
    const execution::ExecutionIngressJournal& source,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::uint64_t terminal_sequence,std::function<int(int)> sync) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      source.last_durable_sequence()!=terminal_sequence ||
      source.last_classified_sequence()!=terminal_sequence ||
      source.gap_state()) return std::nullopt;
  const auto identity=source.file_identity();
  if (!identity || !registered(source,registry,identity->device,
                                identity->inode)) return std::nullopt;
  const auto bytes=encode(source.stream(),identity->device,identity->inode,
                          terminal_sequence);
  const int fd=::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|
                     O_CLOEXEC,S_IRUSR|S_IWUSR);
  if (fd<0) return std::nullopt;
  struct stat info{};
  const bool ok=write_all(fd,bytes) &&
                (!sync || sync(fd)==0) && ::fsync(fd)==0 &&
                same_file(fd,path,info) && sync_parent(path) &&
                registered(source,registry,identity->device,
                           identity->inode) &&
                source.last_durable_sequence()==terminal_sequence &&
                source.last_classified_sequence()==terminal_sequence &&
                !source.gap_state();
  ::close(fd);
  if (!ok) return std::nullopt;
  SimulatedTerminalCandidateV1 result;
  result.path_=path; result.stream_=source.stream();
  result.wal_device_=identity->device; result.wal_inode_=identity->inode;
  result.terminal_sequence_=terminal_sequence;
  result.file_device_=static_cast<std::uint64_t>(info.st_dev);
  result.file_inode_=static_cast<std::uint64_t>(info.st_ino);
  result.checksum_=static_cast<std::uint32_t>(get(bytes,kFrame-8,4));
  return result;
}

std::optional<SimulatedTerminalCandidateV1>
SimulatedTerminalCandidateV1::recover(const std::filesystem::path& path) {
  if (!path.is_absolute() || path.lexically_normal()!=path) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat info{};
  if (!same_file(fd,path,info) || info.st_size!=
      static_cast<off_t>(kFrame)) { ::close(fd); return std::nullopt; }
  Bytes bytes(kFrame);
  const bool ok=read_all(fd,bytes) && same_file(fd,path,info) &&
                info.st_size==static_cast<off_t>(kFrame);
  ::close(fd);
  if (!ok || bytes[0]!='G' || bytes[1]!='T' || bytes[2]!='T' ||
      bytes[3]!='1' || get(bytes,4,4)!=kFrame || get(bytes,8,2)!=1 ||
      get(bytes,kFrame-4,4)!=kMarker ||
      get(bytes,kFrame-8,4)!=crc(bytes.data(),kFrame-8))
    return std::nullopt;
  SimulatedTerminalCandidateV1 result;
  result.path_=path;
  result.stream_={get(bytes,10,8),get(bytes,18,8),
                  get(bytes,26,8),get(bytes,34,8)};
  result.wal_device_=get(bytes,42,8);
  result.wal_inode_=get(bytes,50,8);
  result.terminal_sequence_=get(bytes,58,8);
  result.file_device_=static_cast<std::uint64_t>(info.st_dev);
  result.file_inode_=static_cast<std::uint64_t>(info.st_ino);
  result.checksum_=static_cast<std::uint32_t>(get(bytes,kFrame-8,4));
  if (!result.stream_.tenant_id || !result.stream_.producer_id ||
      !result.stream_.partition_key || !result.stream_.epoch ||
      !result.wal_device_ || !result.wal_inode_) return std::nullopt;
  return result;
}

bool SimulatedTerminalCandidateV1::matches(
    const execution::ExecutionIngressJournal& source,
    const execution_flow::DurableIngressSourceRegistry& registry) const {
  const auto current=recover(path_);
  return current && current->file_device_==file_device_ &&
         current->file_inode_==file_inode_ &&
         current->checksum_==checksum_ &&
         key(current->stream_)==key(stream_) &&
         current->wal_device_==wal_device_ &&
         current->wal_inode_==wal_inode_ &&
         current->terminal_sequence_==terminal_sequence_ &&
         key(source.stream())==key(stream_) &&
         source.last_durable_sequence()==terminal_sequence_ &&
         source.last_classified_sequence()==terminal_sequence_ &&
         !source.gap_state() &&
         registered(source,registry,wal_device_,wal_inode_);
}

} // namespace gtrader::gateway_sim

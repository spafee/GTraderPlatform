#include <gtrader/runtime/simulated_quorum_identity_file_v1.hpp>

#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace gtrader::runtime {
namespace {
using Bytes=std::vector<std::uint8_t>;
// Version 2 binds the verified effect prefix as well as both grant terms.
constexpr std::size_t kFrameSize=200,kMaximum=16U*1024U*1024U;

class Descriptor {
  int fd_{-1};
public:
  explicit Descriptor(int fd):fd_(fd) {}
  ~Descriptor() { if (fd_>=0) ::close(fd_); }
  Descriptor(const Descriptor&)=delete;
  Descriptor& operator=(const Descriptor&)=delete;
  int get() const { return fd_; }
};

void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    bytes.push_back(static_cast<std::uint8_t>(value>>(8*i)));
}
std::uint64_t get(const Bytes& bytes,std::size_t offset,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i)
    value=(value<<8)|bytes[offset+static_cast<std::size_t>(i)];
  return value;
}
bool valid_identity(const SimulatedQuorumIdentityV1& value) {
  if (!value.scope.tenant_id || !value.scope.producer_id ||
      !value.scope.partition_key || !value.cluster_id ||
      !value.genesis_nonce || !value.genesis_create_revision ||
      value.highest_revision<value.genesis_create_revision ||
      value.highest_effect_count>
          value.highest_revision-value.genesis_create_revision ||
      (!value.highest_effect_count &&
       value.highest_effect_digest!=std::array<std::uint8_t,32>{}) ||
      value.namespace_id.empty() || value.namespace_id.size()>64)
    return false;
  for (unsigned char c:value.namespace_id)
    if (!(c>='0' && c<='9') && !(c>='A' && c<='Z') &&
        !(c>='a' && c<='z') && c!='-' && c!='_') return false;
  return true;
}
bool same_identity(const SimulatedQuorumIdentityV1& a,
                   const SimulatedQuorumIdentityV1& b) {
  return a.scope==b.scope && a.namespace_id==b.namespace_id &&
      a.cluster_id==b.cluster_id && a.genesis_nonce==b.genesis_nonce &&
      a.genesis_create_revision==b.genesis_create_revision;
}
bool advances(const SimulatedQuorumIdentityV1& prior,
              const SimulatedQuorumIdentityV1& next) {
  return same_identity(prior,next) &&
      next.highest_revision>=prior.highest_revision &&
      next.highest_receiver_term>=prior.highest_receiver_term &&
      next.highest_writer_term>=prior.highest_writer_term &&
      next.highest_effect_count>=prior.highest_effect_count &&
      (next.highest_effect_count!=prior.highest_effect_count ||
       next.highest_effect_digest==prior.highest_effect_digest);
}
Bytes encode(const SimulatedQuorumIdentityV1& value) {
  Bytes bytes{'G','Q','W','2'};
  put(bytes,kFrameSize,4);
  put(bytes,2,2);
  put(bytes,value.namespace_id.size(),2);
  put(bytes,value.scope.tenant_id,8);
  put(bytes,value.scope.producer_id,8);
  put(bytes,value.scope.partition_key,8);
  put(bytes,value.cluster_id,8);
  put(bytes,value.genesis_nonce,8);
  put(bytes,value.genesis_create_revision,8);
  put(bytes,value.highest_revision,8);
  put(bytes,value.highest_receiver_term,8);
  put(bytes,value.highest_writer_term,8);
  for (unsigned char c:value.namespace_id) bytes.push_back(c);
  bytes.resize(148,0);
  put(bytes,value.highest_effect_count,8);
  bytes.insert(bytes.end(),value.highest_effect_digest.begin(),
               value.highest_effect_digest.end());
  bytes.resize(kFrameSize-8,0);
  put(bytes,journal_crc32_v1(bytes),4);
  put(bytes,kJournalCommitMarkerV1,4);
  return bytes;
}
std::optional<SimulatedQuorumIdentityV1> decode(const Bytes& bytes) {
  if (bytes.size()!=kFrameSize || bytes[0]!='G' || bytes[1]!='Q' ||
      bytes[2]!='W' || bytes[3]!='2' || get(bytes,4,4)!=kFrameSize ||
      get(bytes,8,2)!=2 || get(bytes,10,2)>64 ||
      get(bytes,kFrameSize-8,4)!=
          journal_crc32_v1(Bytes(bytes.begin(),bytes.end()-8)) ||
      get(bytes,kFrameSize-4,4)!=kJournalCommitMarkerV1)
    return std::nullopt;
  const auto length=static_cast<std::size_t>(get(bytes,10,2));
  for (std::size_t i=84+length;i<148;++i)
    if (bytes[i]) return std::nullopt;
  for (std::size_t i=188;i<kFrameSize-8;++i)
    if (bytes[i]) return std::nullopt;
  SimulatedQuorumIdentityV1 value;
  value.scope={get(bytes,12,8),get(bytes,20,8),get(bytes,28,8)};
  value.cluster_id=get(bytes,36,8);
  value.genesis_nonce=get(bytes,44,8);
  value.genesis_create_revision=get(bytes,52,8);
  value.highest_revision=get(bytes,60,8);
  value.highest_receiver_term=get(bytes,68,8);
  value.highest_writer_term=get(bytes,76,8);
  value.namespace_id.assign(reinterpret_cast<const char*>(bytes.data()+84),
                            length);
  value.highest_effect_count=get(bytes,148,8);
  std::copy_n(bytes.begin()+156,value.highest_effect_digest.size(),
              value.highest_effect_digest.begin());
  return valid_identity(value) ? std::optional{value} : std::nullopt;
}
bool valid_path(const std::filesystem::path& path) {
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      path.native().find('\0')!=std::string::npos) return false;
  for (auto parent=path.parent_path();!parent.empty();
       parent=parent.parent_path()) {
    struct stat info{};
    if (::lstat(parent.c_str(),&info)!=0 || !S_ISDIR(info.st_mode))
      return false;
    if (parent==parent.root_path()) break;
  }
  return true;
}
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      opened.st_nlink==1 && named.st_nlink==1 &&
      opened.st_uid==::geteuid() && named.st_uid==::geteuid() &&
      (opened.st_mode&0777)==0600 && (named.st_mode&0777)==0600 &&
      opened.st_size==named.st_size && opened.st_size>=0 &&
      opened.st_size<=static_cast<off_t>(kMaximum) &&
      opened.st_size%static_cast<off_t>(kFrameSize)==0;
}
bool sync_parent(const std::filesystem::path& path) {
  const Descriptor directory(::open(path.parent_path().c_str(),
      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  return directory.get()>=0 && ::fsync(directory.get())==0;
}
std::optional<SimulatedQuorumIdentityV1> read_last(int fd,off_t size) {
  if (size<=0 || size%static_cast<off_t>(kFrameSize)!=0)
    return std::nullopt;
  std::optional<SimulatedQuorumIdentityV1> last;
  Bytes bytes(kFrameSize);
  for (off_t offset=0;offset<size;offset+=kFrameSize) {
    if (!journal_read_exact_v1(fd,offset,bytes.data(),bytes.size()))
      return std::nullopt;
    const auto value=decode(bytes);
    if (!value || (last && !advances(*last,*value)))
      return std::nullopt;
    last=value;
  }
  return last;
}
} // namespace

bool SimulatedQuorumIdentityFileV1::append(
    const std::filesystem::path& path,
    const SimulatedQuorumIdentityV1& identity) {
  try {
    if (!valid_path(path) || !valid_identity(identity)) return false;
    const Descriptor file(::open(path.c_str(),
        O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600));
    if (file.get()<0 || ::flock(file.get(),LOCK_EX)!=0 ||
        !same_file(file.get(),path)) return false;
    struct stat info{};
    if (::fstat(file.get(),&info)!=0) return false;
    if (info.st_size) {
      const auto last=read_last(file.get(),info.st_size);
      if (!last || !advances(*last,identity))
        return false;
      if (last->highest_revision==identity.highest_revision &&
          last->highest_receiver_term==identity.highest_receiver_term &&
          last->highest_writer_term==identity.highest_writer_term &&
          last->highest_effect_count==identity.highest_effect_count)
        return ::fsync(file.get())==0 && sync_parent(path) &&
            same_file(file.get(),path);
    }
    if (info.st_size>static_cast<off_t>(kMaximum-kFrameSize) ||
        ::lseek(file.get(),0,SEEK_END)!=info.st_size) return false;
    const auto bytes=encode(identity);
    return journal_write_exact_v1(file.get(),bytes.data(),bytes.size()) &&
        ::fsync(file.get())==0 && sync_parent(path) &&
        same_file(file.get(),path);
  } catch (...) { return false; }
}

std::optional<SimulatedQuorumIdentityV1> SimulatedQuorumIdentityFileV1::read(
    const std::filesystem::path& path) {
  try {
    if (!valid_path(path)) return std::nullopt;
    const Descriptor file(::open(path.c_str(),
        O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
    if (file.get()<0 || ::flock(file.get(),LOCK_SH)!=0 ||
        !same_file(file.get(),path)) return std::nullopt;
    struct stat info{};
    if (::fstat(file.get(),&info)!=0 || !info.st_size ||
        ::fsync(file.get())!=0 || !sync_parent(path)) return std::nullopt;
    const auto value=read_last(file.get(),info.st_size);
    return value && same_file(file.get(),path) ? value : std::nullopt;
  } catch (...) { return std::nullopt; }
}

} // namespace gtrader::runtime

#include <gtrader/runtime/simulated_receiver_prefix_file_v1.hpp>

#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <cstdint>
#include <fcntl.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::runtime {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::size_t kHeader=48,kTrailer=8,kMaximum=16U*1024U*1024U;
// A GFE1 effect frame needs at least 51 bytes. This permits every effect
// count that fits in its 16 MiB authority log without allowing unbounded
// candidate allocation.
constexpr std::size_t kMaximumEffects=kMaximum/51U;

class Descriptor {
  int value_{-1};
public:
  explicit Descriptor(int value) noexcept :value_(value) {}
  ~Descriptor() { if (value_>=0) ::close(value_); }
  Descriptor(const Descriptor&)=delete;
  Descriptor& operator=(const Descriptor&)=delete;
  [[nodiscard]] int get() const noexcept { return value_; }
};

bool valid_path(const std::filesystem::path& path) {
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      path.native().find('\0')!=std::string::npos) return false;
  for (auto parent=path.parent_path(); !parent.empty();
       parent=parent.parent_path()) {
    struct stat info{};
    if (::lstat(parent.c_str(),&info)!=0 || !S_ISDIR(info.st_mode))
      return false;
    if (parent==parent.root_path()) break;
  }
  return true;
}
bool same_file(int fd,const std::filesystem::path& path,std::size_t size) {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_nlink==1 && named.st_nlink==1 &&
      (opened.st_uid==::geteuid() || opened.st_uid==0) &&
      (opened.st_mode&0222)==0 && (named.st_mode&0222)==0 &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      opened.st_size==static_cast<off_t>(size) &&
      named.st_size==static_cast<off_t>(size);
}
bool sync_parent(const std::filesystem::path& path) {
  const Descriptor directory(::open(path.parent_path().c_str(),
      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  return directory.get()>=0 && ::fsync(directory.get())==0;
}
void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    bytes.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& bytes,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i)
    value=(value<<8U)|bytes[at+static_cast<std::size_t>(i)];
  return value;
}
bool valid_prefix(const SimulatedReceiverPrefixV1& prefix) {
  if (!prefix.scope.tenant_id || !prefix.scope.producer_id ||
      !prefix.scope.partition_key ||
      prefix.effects.size()>kMaximumEffects) return false;
  std::set<std::uint64_t> ids;
  std::size_t size=kHeader+kTrailer;
  for (const auto& [id,payload]:prefix.effects) {
    if (!id || payload.empty() || payload.size()>1024 ||
        !ids.insert(id).second || size>kMaximum-10-payload.size())
      return false;
    size+=10+payload.size();
  }
  return true;
}
Bytes encode(const SimulatedReceiverPrefixV1& prefix) {
  Bytes bytes{'G','R','P','1'};
  put(bytes,0,4);
  put(bytes,1,2); put(bytes,1,2);
  put(bytes,prefix.scope.tenant_id,8);
  put(bytes,prefix.scope.producer_id,8);
  put(bytes,prefix.scope.partition_key,8);
  put(bytes,prefix.term,8);
  put(bytes,prefix.effects.size(),4);
  for (const auto& [id,payload]:prefix.effects) {
    put(bytes,id,8); put(bytes,payload.size(),2);
    bytes.insert(bytes.end(),payload.begin(),payload.end());
  }
  const auto size=bytes.size()+kTrailer;
  for (int i=0;i<4;++i)
    bytes[4+static_cast<std::size_t>(i)]=
        static_cast<std::uint8_t>(size>>(8*(3-i)));
  put(bytes,journal_crc32_v1(bytes),4);
  put(bytes,kJournalCommitMarkerV1,4);
  return bytes;
}
JournalFrameStatusV1 validate(std::uint16_t version,std::uint32_t size) noexcept {
  if (version!=1) return JournalFrameStatusV1::UnsupportedVersion;
  return size>=kHeader+kTrailer && size<=kMaximum ?
      JournalFrameStatusV1::Frame : JournalFrameStatusV1::Corrupt;
}
constexpr JournalReplayLayoutV1 kLayout{{'G','R','P','1'},8,kHeader,
    kMaximum,validate};
std::optional<SimulatedReceiverPrefixV1> decode(const Bytes& bytes) {
  if (bytes.size()<kHeader+kTrailer || get(bytes,10,2)!=1) return {};
  SimulatedReceiverPrefixV1 prefix;
  prefix.scope={get(bytes,12,8),get(bytes,20,8),get(bytes,28,8)};
  prefix.term=get(bytes,36,8);
  const auto count=static_cast<std::size_t>(get(bytes,44,4));
  if (count>kMaximumEffects) return {};
  std::size_t at=48;
  for (std::size_t i=0;i<count;++i) {
    if (at+10>bytes.size()-kTrailer) return {};
    const auto id=get(bytes,at,8);
    const auto length=static_cast<std::size_t>(get(bytes,at+8,2));
    at+=10;
    if (length>bytes.size()-kTrailer-at) return {};
    prefix.effects.emplace_back(id,std::string(
        reinterpret_cast<const char*>(bytes.data()+at),length));
    at+=length;
  }
  if (at!=bytes.size()-kTrailer || !valid_prefix(prefix)) return {};
  return prefix;
}
} // namespace

bool SimulatedReceiverPrefixFileV1::publish(
    const std::filesystem::path& path,
    const SimulatedReceiverPrefixV1& prefix) {
  try {
    if (!valid_path(path) || !valid_prefix(prefix)) return false;
    const auto bytes=encode(prefix);
    const Descriptor file(::open(path.c_str(),
        O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
    if (file.get()<0 ||
        !journal_write_exact_v1(file.get(),bytes.data(),bytes.size()) ||
        ::fchmod(file.get(),0400)!=0 || ::fsync(file.get())!=0 ||
        !sync_parent(path) || !same_file(file.get(),path,bytes.size()))
      return false;
    Bytes observed(bytes.size());
    return journal_read_exact_v1(file.get(),0,observed.data(),observed.size()) &&
        observed==bytes && same_file(file.get(),path,bytes.size());
  } catch (...) { return false; }
}

std::optional<SimulatedReceiverPrefixV1> SimulatedReceiverPrefixFileV1::read(
    const std::filesystem::path& path) {
  try {
    if (!valid_path(path)) return {};
    const Descriptor file(::open(path.c_str(),
        O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
    struct stat info{};
    if (file.get()<0 || ::fstat(file.get(),&info)!=0 ||
        info.st_size<static_cast<off_t>(kHeader+kTrailer) ||
        info.st_size>static_cast<off_t>(kMaximum) ||
        !same_file(file.get(),path,static_cast<std::size_t>(info.st_size)))
      return {};
    const auto size=static_cast<std::size_t>(info.st_size);
    if (::fsync(file.get())!=0 || !sync_parent(path)) return {};
    const auto frame=read_journal_frame_v1(file.get(),0,size,kLayout);
    if (frame.status!=JournalFrameStatusV1::Frame ||
        frame.bytes.size()!=size) return {};
    const auto prefix=decode(frame.bytes);
    if (!prefix) return {};
    Bytes rechecked(size);
    if (!journal_read_exact_v1(file.get(),0,rechecked.data(),size) ||
        rechecked!=frame.bytes || !same_file(file.get(),path,size)) return {};
    return prefix;
  } catch (...) { return {}; }
}

} // namespace gtrader::runtime

#include <gtrader/source_retirement/retirement_transition_v1.hpp>

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::source_retirement {
namespace {
using Bytes=std::vector<std::uint8_t>;
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kHeader=10,kTrailer=8,kMax=2*1024*1024;
void put(Bytes& out,std::uint64_t value,int width) {
  for (int i=width-1;i>=0;--i)
    out.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
std::uint64_t get(const Bytes& in,std::size_t at,int width) {
  std::uint64_t value{};
  for (int i=0;i<width;++i) value=(value<<8)|in[at+static_cast<std::size_t>(i)];
  return value;
}
std::uint32_t crc(const std::uint8_t* data,std::size_t size) {
  std::uint32_t running=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    running^=data[i];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
  }
  return ~running;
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
bool stable_stat(const struct stat& a,const struct stat& b) {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
      a.st_size==b.st_size &&
#ifdef __APPLE__
      a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
      a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
      a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
      a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
      a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
      a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
      a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
      a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
Bytes encode(const Bytes& evidence) {
  Bytes out{'G','T','R','T'};
  put(out,kHeader+evidence.size()+kTrailer,4);
  put(out,1,2);
  out.insert(out.end(),evidence.begin(),evidence.end());
  put(out,crc(out.data(),out.size()),4);
  put(out,kMarker,4);
  return out;
}
bool valid(const Bytes& bytes) {
  return bytes.size()>=kHeader+kTrailer && bytes.size()<=kMax &&
      bytes[0]=='G' && bytes[1]=='T' && bytes[2]=='R' && bytes[3]=='T' &&
      get(bytes,4,4)==bytes.size() && get(bytes,8,2)==1 &&
      get(bytes,bytes.size()-4,4)==kMarker &&
      get(bytes,bytes.size()-8,4)==
          crc(bytes.data(),bytes.size()-kTrailer);
}
} // namespace

std::optional<DurableRetirementTransitionV1>
DurableRetirementTransitionV1::publish(
    const std::filesystem::path& path,
    const RetirementReadinessV1& readiness,
    const RetirementReadinessInputsV1& inputs,
    std::function<int(int)> before_sync) {
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      readiness.evidence().empty() ||
      readiness.evidence().size()>kMax-kHeader-kTrailer ||
      !readiness.matches_exact(inputs)) return std::nullopt;
  const auto bytes=encode(readiness.evidence());
  const int fd=::open(path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|
                      O_CLOEXEC,S_IRUSR|S_IWUSR);
  if (fd<0) return std::nullopt;
  struct stat info{};
  Bytes written(bytes.size());
  const bool ok=write_all(fd,bytes) &&
      (!before_sync || before_sync(fd)==0) && ::fsync(fd)==0 &&
      same_file(fd,path,info) &&
      read_at(fd,written) && written==bytes && sync_parent(path) &&
      readiness.matches_exact(inputs) && same_file(fd,path,info);
  ::close(fd);
  if (!ok) return std::nullopt;
  return recover(path,inputs,std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),bytes.size(),
      get(bytes,bytes.size()-kTrailer,4)});
}

std::optional<DurableRetirementTransitionV1>
DurableRetirementTransitionV1::recover(
    const std::filesystem::path& path,
    const RetirementReadinessInputsV1& inputs,
    std::optional<std::array<std::uint64_t,4>> expected,
    std::function<int(int)> before_sync) {
  if (!path.is_absolute() || path.lexically_normal()!=path)
    return std::nullopt;
  const int fd=::open(path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  if (!same_file(fd,path,before) || before.st_size<0 ||
      before.st_size>static_cast<off_t>(kMax)) {
    ::close(fd); return std::nullopt;
  }
  Bytes bytes(static_cast<std::size_t>(before.st_size));
  const bool ok=read_at(fd,bytes) && same_file(fd,path,after) &&
      stable_stat(before,after);
  if (!ok || !valid(bytes)) { ::close(fd); return std::nullopt; }
  const auto identity=std::pair{static_cast<std::uint64_t>(before.st_dev),
                                 static_cast<std::uint64_t>(before.st_ino)};
  const std::array<std::uint64_t,4> bound{
      identity.first,identity.second,bytes.size(),
      get(bytes,bytes.size()-kTrailer,4)};
  if (expected && *expected!=bound) { ::close(fd); return std::nullopt; }
  const Bytes evidence(bytes.begin()+static_cast<std::ptrdiff_t>(kHeader),
                       bytes.end()-static_cast<std::ptrdiff_t>(kTrailer));
  const auto readiness=RetirementReadinessV1::capture(inputs);
  if (!readiness || readiness->evidence()!=evidence) {
    ::close(fd); return std::nullopt;
  }
  Bytes checked(bytes.size());
  struct stat final_info{},final_after{};
  const bool durable=(!before_sync || before_sync(fd)==0) &&
      ::fsync(fd)==0 && same_file(fd,path,final_info) &&
      sync_parent(path) && read_at(fd,checked) && checked==bytes &&
      same_file(fd,path,final_after) && stable_stat(final_info,final_after);
  if (!durable) { ::close(fd); return std::nullopt; }
  const auto confirmed=RetirementReadinessV1::capture(inputs);
  if (!confirmed || confirmed->evidence()!=evidence) {
    ::close(fd); return std::nullopt;
  }
  Bytes final_bytes(bytes.size());
  struct stat last_before{},last_after{};
  const bool final_valid=same_file(fd,path,last_before) &&
      last_before.st_size==static_cast<off_t>(bytes.size()) &&
      read_at(fd,final_bytes) && final_bytes==bytes &&
      same_file(fd,path,last_after) && stable_stat(last_before,last_after);
  ::close(fd);
  if (!final_valid) return std::nullopt;
  DurableRetirementTransitionV1 result;
  result.path_=path;
  result.device_=identity.first;
  result.inode_=identity.second;
  result.size_=bytes.size();
  result.checksum_=static_cast<std::uint32_t>(bound[3]);
  result.evidence_=evidence;
  return result;
}

bool DurableRetirementTransitionV1::matches_exact(
    const RetirementReadinessInputsV1& inputs) const {
  const auto current=recover(path_,inputs,bound_cut());
  return current && current->checksum_==checksum_ &&
      current->evidence_==evidence_;
}

std::optional<DurableRetirementTransitionV1>
DurableRetirementTransitionV1::recover_bound(
    const std::filesystem::path& path,
    const std::array<std::uint64_t,4>& expected) {
  if (!path.is_absolute() || path.lexically_normal()!=path)
    return std::nullopt;
  const int fd=::open(path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  if (!same_file(fd,path,before) || before.st_size<0 ||
      before.st_size>static_cast<off_t>(kMax)) {
    ::close(fd); return std::nullopt;
  }
  Bytes bytes(static_cast<std::size_t>(before.st_size));
  const bool initial=read_at(fd,bytes) && same_file(fd,path,after) &&
      stable_stat(before,after) && valid(bytes);
  const std::array<std::uint64_t,4> cut{
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),bytes.size(),
      initial ? get(bytes,bytes.size()-kTrailer,4) : 0};
  if (!initial || cut!=expected) { ::close(fd); return std::nullopt; }
  Bytes checked(bytes.size());
  struct stat synced{},final_info{};
  const bool durable=::fsync(fd)==0 && same_file(fd,path,synced) &&
      sync_parent(path) && read_at(fd,checked) && checked==bytes &&
      same_file(fd,path,final_info) && stable_stat(synced,final_info);
  ::close(fd);
  if (!durable) return std::nullopt;
  DurableRetirementTransitionV1 result;
  result.path_=path;
  result.device_=cut[0]; result.inode_=cut[1]; result.size_=cut[2];
  result.checksum_=static_cast<std::uint32_t>(cut[3]);
  result.evidence_=Bytes(bytes.begin()+static_cast<std::ptrdiff_t>(kHeader),
                         bytes.end()-static_cast<std::ptrdiff_t>(kTrailer));
  return result;
}

} // namespace gtrader::source_retirement

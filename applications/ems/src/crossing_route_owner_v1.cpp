#include <gtrader/ems/crossing_route_owner_v1.hpp>

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::ems {
namespace {
using Frame=std::array<std::uint8_t,40>;
constexpr std::uint8_t kMagic[]{'C','R','O','1'};
constexpr std::uint8_t kCommit[]{'C','M','I','T'};
void put(Frame& frame,std::size_t& at,std::uint64_t value,unsigned width) {
  for (unsigned i=0;i<width;++i)
    frame[at++]=static_cast<std::uint8_t>(value>>((width-i-1)*8));
}
std::uint64_t get(const Frame& frame,std::size_t& at,unsigned width) {
  std::uint64_t value{};
  for (unsigned i=0;i<width;++i) value=(value<<8)|frame[at++];
  return value;
}
std::uint32_t crc32(const std::uint8_t* data,std::size_t size) noexcept {
  std::uint32_t value=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    value^=data[i];
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(value&1U);
      value=(value>>1U)^(0xedb88320U&mask);
    }
  }
  return ~value;
}
std::uint32_t prefix_crc(const std::vector<Frame>& frames,
                         std::size_t count) noexcept {
  std::uint32_t value=0xffffffffU;
  for (std::size_t i=0;i<count;++i)
    for (const auto byte:frames[i]) {
      value^=byte;
      for (int bit=0;bit<8;++bit) {
        const auto mask=0U-(value&1U);
        value=(value>>1U)^(0xedb88320U&mask);
      }
    }
  return ~value;
}
std::uint32_t prefix_crc(const std::vector<Frame>& frames) noexcept {
  return prefix_crc(frames,frames.size());
}
bool same_times(const struct stat& a,const struct stat& b) noexcept {
#ifdef __APPLE__
  return a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
         a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
         a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
         a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
  return a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
         a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
         a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
         a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
Frame encode(std::uint64_t tenant,std::uint64_t reservation,
             CrossingRouteKindV1 kind,std::uint64_t plan_id) {
  Frame frame{};
  for (std::size_t i=0;i<4;++i) frame[i]=kMagic[i];
  std::size_t at=4;
  put(frame,at,1,2);
  put(frame,at,static_cast<std::uint8_t>(kind),2);
  put(frame,at,tenant,8);
  put(frame,at,reservation,8);
  put(frame,at,plan_id,8);
  put(frame,at,crc32(frame.data(),32),4);
  for (std::size_t i=0;i<4;++i) frame[at++]=kCommit[i];
  return frame;
}
struct Decoded {
  std::uint64_t tenant{},reservation{},plan_id{};
  CrossingRouteKindV1 kind{CrossingRouteKindV1::Gro1};
};
std::optional<Decoded> decode(const Frame& frame) {
  for (std::size_t i=0;i<4;++i)
    if (frame[i]!=kMagic[i] || frame[36+i]!=kCommit[i])
      return std::nullopt;
  std::size_t at=4;
  const auto version=get(frame,at,2);
  const auto kind=get(frame,at,2);
  Decoded value;
  value.tenant=get(frame,at,8);
  value.reservation=get(frame,at,8);
  value.plan_id=get(frame,at,8);
  const auto checksum=get(frame,at,4);
  if (version!=1 || (kind!=1 && kind!=2) || !value.tenant ||
      !value.reservation || !value.plan_id ||
      checksum!=crc32(frame.data(),32)) return std::nullopt;
  value.kind=static_cast<CrossingRouteKindV1>(kind);
  return value;
}
bool same_file(int fd,const std::filesystem::path& path) noexcept {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
bool sync_parent(const std::filesystem::path& path) noexcept {
  const auto parent=path.has_parent_path()?path.parent_path():
                                      std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool read_frame(int fd,std::uint64_t offset,Frame& frame) noexcept {
  std::size_t at{};
  while (at<frame.size()) {
    const auto n=::pread(fd,frame.data()+at,frame.size()-at,
                         static_cast<off_t>(offset+at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
} // namespace

CrossingRouteOwnerV1::CrossingRouteOwnerV1(std::filesystem::path path,
    CrossingRouteOwnerOpenModeV1 mode,std::function<int(int)> sync,
    std::optional<CrossingRouteRegistryIdentityV1> expected)
    :path_(std::move(path)),owner_pid_(::getpid()),
     sync_(sync?std::move(sync):std::function<int(int)>(::fsync)) {
  bool created=false;
  if (mode==CrossingRouteOwnerOpenModeV1::CreateIfMissing && !expected) {
    fd_=::open(path_.c_str(),O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd_>=0) created=true;
    else if (errno!=EEXIST) return;
  }
  if (fd_<0) fd_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (fd_<0) {
    if (errno==ENOENT) status_=CrossingRouteOwnerStatusV1::Missing;
    return;
  }
  if (::flock(fd_,LOCK_EX|LOCK_NB)!=0) {
    status_=errno==EWOULDBLOCK?CrossingRouteOwnerStatusV1::WriterBusy:
                                    CrossingRouteOwnerStatusV1::IoError;
    return;
  }
  struct stat info{};
  if (!same_file(fd_,path_) || ::fstat(fd_,&info)!=0 ||
      (expected &&
       (static_cast<std::uint64_t>(info.st_dev)!=expected->device ||
        static_cast<std::uint64_t>(info.st_ino)!=expected->inode)) ||
      (created && !sync_parent(path_))) return;
  recover();
}
CrossingRouteOwnerV1::~CrossingRouteOwnerV1() {
  if (fd_>=0) ::close(fd_);
}
void CrossingRouteOwnerV1::recover() {
  struct stat info{};
  if (!same_file(fd_,path_) || ::fstat(fd_,&info)!=0 || info.st_size<0)
    return;
  const auto size=static_cast<std::uint64_t>(info.st_size);
  if (size%Frame{}.size()) {
    status_=CrossingRouteOwnerStatusV1::UncertainTail;
    return;
  }
  for (std::uint64_t at=0;at<size;at+=Frame{}.size()) {
    Frame frame{};
    if (!read_frame(fd_,at,frame)) return;
    const auto entry=decode(frame);
    if (!entry) { status_=CrossingRouteOwnerStatusV1::Corrupt; return; }
    const auto key=std::pair{entry->tenant,entry->reservation};
    if (choices_.contains(key)) {
      status_=CrossingRouteOwnerStatusV1::Corrupt; return;
    }
    choices_.emplace(key,Choice{entry->kind,entry->plan_id});
    frames_.push_back(frame);
  }
  status_=bytes_match()?CrossingRouteOwnerStatusV1::Ready:
                        CrossingRouteOwnerStatusV1::Corrupt;
}
bool CrossingRouteOwnerV1::bytes_match() const noexcept {
  struct stat info{},after{};
  if (owner_pid_!=::getpid() || !same_file(fd_,path_) ||
      ::fstat(fd_,&info)!=0 || info.st_size<0 ||
      static_cast<std::uint64_t>(info.st_size)!=frames_.size()*Frame{}.size())
    return false;
  for (std::size_t i=0;i<frames_.size();++i) {
    Frame actual{};
    if (!read_frame(fd_,i*Frame{}.size(),actual) || actual!=frames_[i])
      return false;
  }
  return same_file(fd_,path_) && ::fstat(fd_,&after)==0 &&
      info.st_size==after.st_size && same_times(info,after);
}
CrossingRouteChoiceStatusV1 CrossingRouteOwnerV1::choose(
    std::uint64_t tenant,std::uint64_t reservation,
    CrossingRouteKindV1 kind,std::uint64_t plan_id) {
  std::lock_guard lock(operation_mutex_);
  if (!healthy_unlocked() || !tenant || !reservation || !plan_id ||
      (kind!=CrossingRouteKindV1::Gro1 && kind!=CrossingRouteKindV1::Gro2))
    return CrossingRouteChoiceStatusV1::Unavailable;
  const auto key=std::pair{tenant,reservation};
  if (const auto found=choices_.find(key);found!=choices_.end())
    return found->second.kind==kind && found->second.plan_id==plan_id ?
        CrossingRouteChoiceStatusV1::Replay:
        CrossingRouteChoiceStatusV1::Conflict;
  const auto frame=encode(tenant,reservation,kind,plan_id);
  const auto offset=frames_.size()*Frame{}.size();
  std::size_t at{};
  while (at<frame.size()) {
    const auto n=::pwrite(fd_,frame.data()+at,frame.size()-at,
                          static_cast<off_t>(offset+at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) {
      status_=CrossingRouteOwnerStatusV1::IoError;
      return CrossingRouteChoiceStatusV1::Unavailable;
    }
    at+=static_cast<std::size_t>(n);
  }
  if (sync_(fd_)!=0 || !same_file(fd_,path_)) {
    status_=CrossingRouteOwnerStatusV1::IoError;
    return CrossingRouteChoiceStatusV1::Unavailable;
  }
  frames_.push_back(frame);
  choices_.emplace(key,Choice{kind,plan_id});
  if (!healthy_unlocked()) {
    status_=CrossingRouteOwnerStatusV1::IoError;
    return CrossingRouteChoiceStatusV1::Unavailable;
  }
  return CrossingRouteChoiceStatusV1::Chosen;
}
std::optional<CrossingRouteWitnessV1> CrossingRouteOwnerV1::capture(
    std::uint64_t tenant,std::uint64_t reservation) const noexcept {
  std::lock_guard lock(operation_mutex_);
  return capture_unlocked(tenant,reservation);
}
std::optional<CrossingRouteWitnessV1> CrossingRouteOwnerV1::capture_unlocked(
    std::uint64_t tenant,std::uint64_t reservation) const noexcept {
  if (!healthy_unlocked()) return std::nullopt;
  const auto found=choices_.find({tenant,reservation});
  if (found==choices_.end()) return std::nullopt;
  struct stat info{};
  if (::fstat(fd_,&info)!=0 || info.st_size<0) return std::nullopt;
  return CrossingRouteWitnessV1{tenant,reservation,found->second.plan_id,
      found->second.kind,static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(info.st_size),prefix_crc(frames_)};
}
bool CrossingRouteOwnerV1::matches(
    const CrossingRouteWitnessV1& witness) const noexcept {
  std::lock_guard lock(operation_mutex_);
  const auto current=capture_unlocked(witness.tenant,witness.reservation);
  return current && current->plan_id==witness.plan_id &&
      current->kind==witness.kind && current->device==witness.device &&
      current->inode==witness.inode &&
      current->byte_size==witness.byte_size &&
      current->prefix_crc32==witness.prefix_crc32;
}
bool CrossingRouteOwnerV1::matches_prefix(
    const CrossingRouteWitnessV1& witness) const noexcept {
  std::lock_guard lock(operation_mutex_);
  if (!healthy_unlocked() || !witness.tenant || !witness.reservation ||
      !witness.plan_id || witness.byte_size==0 ||
      witness.byte_size%Frame{}.size()!=0 ||
      witness.byte_size>frames_.size()*Frame{}.size()) return false;
  struct stat info{};
  if (::fstat(fd_,&info)!=0 || info.st_size<0 ||
      static_cast<std::uint64_t>(info.st_dev)!=witness.device ||
      static_cast<std::uint64_t>(info.st_ino)!=witness.inode)
    return false;
  const auto count=witness.byte_size/Frame{}.size();
  if (prefix_crc(frames_,count)!=witness.prefix_crc32) return false;
  for (std::size_t i=0;i<count;++i) {
    const auto entry=decode(frames_[i]);
    if (entry && entry->tenant==witness.tenant &&
        entry->reservation==witness.reservation)
      return entry->kind==witness.kind && entry->plan_id==witness.plan_id;
  }
  return false;
}
} // namespace gtrader::ems

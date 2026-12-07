#include <gtrader/ems/gro2_wal_v1.hpp>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::ems {
namespace {
bool same_file(int fd,const std::filesystem::path& path) noexcept {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
         ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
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
bool sync_parent(const std::filesystem::path& path) noexcept {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool read_at(int fd,std::uint64_t offset,Gro2FrameV1& frame,
             Gro2ReadStatsV1& stats) noexcept {
  std::size_t at{};
  while (at<frame.size()) {
    ++stats.pread_calls;
    const auto n=::pread(fd,frame.data()+at,frame.size()-at,
                         static_cast<off_t>(offset+at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
    stats.bytes_read+=static_cast<std::uint64_t>(n);
  }
  ++stats.complete_frames_read;
  return true;
}
bool write_all(int fd,const Gro2FrameV1& frame,
               const std::function<ssize_t(int,const void*,std::size_t)>&
                   writer) {
  std::size_t at{};
  while (at<frame.size()) {
    const auto n=writer(fd,frame.data()+at,frame.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
} // namespace

Gro2WalV1::Gro2WalV1(std::filesystem::path path,Gro2WalOpenModeV1 mode,
                     std::function<int(int)> sync,
                     std::function<ssize_t(int,const void*,std::size_t)> write)
    :path_(std::move(path)),owner_pid_(::getpid()),
     sync_(sync ? std::move(sync) : std::function<int(int)>(::fsync)),
     write_(write ? std::move(write) :
            std::function<ssize_t(int,const void*,std::size_t)>(::write)) {
  bool created=false;
  if (mode==Gro2WalOpenModeV1::CreateIfMissing ||
      mode==Gro2WalOpenModeV1::CreateNew) {
    descriptor_=::open(path_.c_str(),
                       O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (descriptor_>=0) created=true;
    else if (errno!=EEXIST || mode==Gro2WalOpenModeV1::CreateNew) return;
  }
  if (descriptor_<0)
    descriptor_=::open(path_.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
  if (descriptor_<0) {
    if (errno==ENOENT) status_=Gro2WalStatusV1::Missing;
    return;
  }
  if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
    status_=errno==EWOULDBLOCK ? Gro2WalStatusV1::WriterBusy :
                                Gro2WalStatusV1::IoError;
    return;
  }
  if (!same_file(descriptor_,path_) || (created && !sync_parent(path_)))
    return;
  recover();
}
Gro2WalV1::~Gro2WalV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
bool Gro2WalV1::path_identity_matches() const noexcept {
  return owner_pid_==::getpid() && same_file(descriptor_,path_);
}
bool Gro2WalV1::bytes_match(const Gro2FrameV1* appended) const noexcept {
  struct stat before{},after{};
  const auto frame_count=journal_.size()+(appended ? 1 : 0);
  if (!path_identity_matches() || ::fstat(descriptor_,&before)!=0 ||
      before.st_size<0 || static_cast<std::uint64_t>(before.st_size)!=
          frame_count*Gro2FrameV1{}.size()) return false;
  std::uint64_t at{};
  Gro2FrameV1 actual{};
  for (const auto& record:journal_) {
    const auto expected=encode_gro2(record);
    if (!expected || !read_at(descriptor_,at,actual,read_stats_) ||
        actual!=*expected)
      return false;
    at+=actual.size();
  }
  if (appended && (!read_at(descriptor_,at,actual,read_stats_) ||
                   actual!=*appended))
    return false;
  return path_identity_matches() && ::fstat(descriptor_,&after)==0 &&
         before.st_size==after.st_size && same_times(before,after);
}
void Gro2WalV1::recover() {
  struct stat info{},after{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<0) return;
  constexpr auto frame_size=Gro2FrameV1{}.size();
  const auto size=static_cast<std::uint64_t>(info.st_size);
  if (size%frame_size) {
    status_=Gro2WalStatusV1::UncertainTail;
    return;
  }
  for (std::uint64_t at=0;at<size;at+=frame_size) {
    Gro2FrameV1 frame{};
    if (!read_at(descriptor_,at,frame,read_stats_)) return;
    const auto record=decode_gro2(frame);
    if (!record) { status_=Gro2WalStatusV1::Corrupt; return; }
    journal_.push_back(*record);
    const auto plan_id=record->fields[0];
    if (record->kind==Gro2KindV1::Ready) {
      if (entries_.contains(plan_id)) {
        status_=Gro2WalStatusV1::Corrupt; return;
      }
      for (const auto& [id,other]:entries_) {
        (void)id;
        if (other.ready.fields[10]==record->fields[10]) {
          status_=Gro2WalStatusV1::Corrupt; return;
        }
      }
      entries_.emplace(plan_id,Entry{*record,false});
    } else {
      const auto found=entries_.find(plan_id);
      if (found==entries_.end() || found->second.unknown ||
          found->second.ready.version!=record->version) {
        status_=Gro2WalStatusV1::Corrupt; return;
      }
      found->second.unknown=true;
    }
  }
  if (!path_identity_matches() || ::fstat(descriptor_,&after)!=0 ||
      info.st_size!=after.st_size || !same_times(info,after) ||
      ::lseek(descriptor_,0,SEEK_END)<0)
    return;
  status_=Gro2WalStatusV1::Ready;
}
bool Gro2WalV1::append_frame(const Gro2RecordV1& record) {
  const auto frame=encode_gro2(record);
  const auto offset=frame && healthy() ?
      ::lseek(descriptor_,0,SEEK_END) : static_cast<off_t>(-1);
  if (offset<0 || static_cast<std::uint64_t>(offset)!=
          journal_.size()*Gro2FrameV1{}.size() ||
      !write_all(descriptor_,*frame,write_) || sync_(descriptor_)!=0 ||
      !bytes_match(&*frame)) {
    status_=Gro2WalStatusV1::IoError;
    return false;
  }
  return true;
}
Gro2ReadyStatusV1 Gro2WalV1::append_ready(const Gro2RecordV1& record) {
  if (!healthy()) return Gro2ReadyStatusV1::Unavailable;
  if (record.kind!=Gro2KindV1::Ready || !encode_gro2(record))
    return Gro2ReadyStatusV1::Conflict;
  const auto plan_id=record.fields[0];
  const auto found=entries_.find(plan_id);
  if (found!=entries_.end())
    return found->second.unknown ? Gro2ReadyStatusV1::AlreadyUnknown :
        (found->second.ready.version==record.version &&
         found->second.ready.fields==record.fields) ?
        Gro2ReadyStatusV1::Replay : Gro2ReadyStatusV1::Conflict;
  for (const auto& [id,other]:entries_) {
    (void)id;
    if (other.ready.fields[10]==record.fields[10])
      return Gro2ReadyStatusV1::Conflict;
  }
  if (!append_frame(record)) return Gro2ReadyStatusV1::IoError;
  try {
    entries_.emplace(plan_id,Entry{record,false});
    journal_.push_back(record);
  } catch (...) {
    status_=Gro2WalStatusV1::IoError;
    return Gro2ReadyStatusV1::IoError;
  }
  return Gro2ReadyStatusV1::Appended;
}
Gro2UnknownStatusV1 Gro2WalV1::append_unknown(std::uint64_t plan_id) {
  if (!healthy()) return Gro2UnknownStatusV1::Unavailable;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return Gro2UnknownStatusV1::Missing;
  if (found->second.unknown) return Gro2UnknownStatusV1::AlreadyUnknown;
  Gro2RecordV1 record;
  record.kind=Gro2KindV1::Unknown;
  record.version=found->second.ready.version;
  record.fields[0]=plan_id;
  if (!append_frame(record)) return Gro2UnknownStatusV1::IoError;
  found->second.unknown=true;
  try {
    journal_.push_back(record);
  } catch (...) {
    status_=Gro2WalStatusV1::IoError;
    return Gro2UnknownStatusV1::IoError;
  }
  return Gro2UnknownStatusV1::Appended;
}
std::optional<bool> Gro2WalV1::unknown(std::uint64_t plan_id) const {
  if (!healthy()) return std::nullopt;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return std::nullopt;
  return found->second.unknown;
}
std::optional<Gro2UnknownEvidenceV1> Gro2WalV1::capture_unknown(
    std::uint64_t plan_id) const {
  if (!healthy()) return std::nullopt;
  const auto entry=entries_.find(plan_id);
  if (entry==entries_.end() || !entry->second.unknown) return std::nullopt;

  constexpr auto frame_size=Gro2FrameV1{}.size();
  const auto ready=std::find_if(journal_.begin(),journal_.end(),[plan_id](const auto& r) {
    return r.kind==Gro2KindV1::Ready && r.fields[0]==plan_id;
  });
  if (ready==journal_.end()) return std::nullopt;
  const auto unknown=std::find_if(ready+1,journal_.end(),[plan_id](const auto& r) {
    return r.kind==Gro2KindV1::Unknown && r.fields[0]==plan_id;
  });
  struct stat info{};
  if (unknown==journal_.end() || sync_(descriptor_)!=0 ||
      !healthy() || ::fstat(descriptor_,&info)!=0) return std::nullopt;
  return Gro2UnknownEvidenceV1{path_,static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      static_cast<std::uint64_t>(ready-journal_.begin())*frame_size,
      static_cast<std::uint64_t>(unknown-journal_.begin())*frame_size,
      *ready,*unknown};
}

std::optional<Gro2RecordV1> Gro2WalV1::ready(
    std::uint64_t plan_id) const {
  if (!healthy()) return std::nullopt;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) return std::nullopt;
  return found->second.ready;
}

std::optional<bool> Gro2WalV1::has_ready_version(
    std::uint16_t version) const {
  if (!healthy()) return std::nullopt;
  return std::any_of(entries_.begin(),entries_.end(),[version](const auto& item) {
    return item.second.ready.version==version;
  });
}

} // namespace gtrader::ems

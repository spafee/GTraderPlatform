#include <gtrader/ems/gro2_sealed_store_v1.hpp>
#include "gro2_history_verifier_v1.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <utility>
#if defined(__APPLE__)
#include <sys/event.h>
#include <poll.h>
#endif

namespace gtrader::ems {
#if defined(__APPLE__)
namespace {
using Path=std::filesystem::path;
struct File {
  int fd;
  explicit File(int value):fd(value) {}
  File(const File&)=delete;
  File& operator=(const File&)=delete;
  ~File() { if (fd>=0) ::close(fd); }
  bool close_writer() noexcept { return ::close(std::exchange(fd,-1))==0; }
};

bool valid(const Path& path,const Gro2PrefixCutV1& cut) {
  return !runtime::HotPathIoScopeV1::active() && cut.inode && cut.byte_cut &&
         cut.byte_cut<=32U*1024U*1024U && path.is_absolute() && path.has_filename() &&
         path.lexically_normal()==path && path.native().find(char{})==std::string::npos;
}

bool bound(const struct stat& st,Gro2ArchiveFileIdV1 id) {
  return static_cast<std::uint64_t>(st.st_dev)==id.device && st.st_ino==id.inode;
}

bool stable(const struct stat& a,const struct stat& b) {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino && a.st_nlink==1 && b.st_nlink==1 &&
         a.st_size==b.st_size && a.st_mode==b.st_mode && a.st_flags==b.st_flags &&
         detail::same_times(a,b);
}

bool read_checked(int fd,const Path& path,const struct stat& before,
                  const Gro2PrefixCutV1& cut,std::vector<std::uint8_t>& bytes) {
  if (!S_ISREG(before.st_mode) || before.st_nlink!=1 ||
      before.st_size!=static_cast<off_t>(cut.byte_cut)) return false;
  bytes.resize(cut.byte_cut);
  decltype(cut.sha256) digest{};
  struct stat after{},named{};
  return runtime::journal_read_exact_v1(fd,0,bytes.data(),bytes.size()) &&
         runtime::plugin_sha256_bytes_v1(bytes,digest) && cut.sha256==digest &&
         ::fstat(fd,&after)==0 && stable(before,after) &&
         ::lstat(path.c_str(),&named)==0 && stable(after,named);
}
}

bool verify_gro2_protected_payload_v1(
    const Gro2ProtectedPayloadV1& receipt,const Gro2PrefixCutV1& expected) {
  const auto& cut=receipt.origin;
  if (!valid(receipt.path,expected) || expected.device!=cut.device ||
      expected.inode!=cut.inode || expected.byte_cut!=cut.byte_cut ||
      expected.sha256!=cut.sha256) return false;
  const auto parent=receipt.path.parent_path();
  File dir(::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  struct stat folder{},installed{};
  if (dir.fd<0 || ::fstat(dir.fd,&folder)!=0 || !bound(folder,receipt.directory)) return false;
  File input(::openat(dir.fd,receipt.path.filename().c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC));
  std::vector<std::uint8_t> bytes;
  return input.fd>=0 && ::flock(input.fd,LOCK_SH|LOCK_NB)==0 &&
         ::fstat(input.fd,&installed)==0 && stable(receipt.installed,installed) &&
         (installed.st_flags&UF_IMMUTABLE) && (installed.st_mode&0777)==0400 &&
         !bound(installed,{cut.device,cut.inode}) &&
         read_checked(input.fd,receipt.path,installed,cut,bytes) &&
         ::lstat(parent.c_str(),&folder)==0 && bound(folder,receipt.directory);
}

std::optional<Gro2ProtectedPayloadV1> publish_gro2_protected_payload_v1(
    const Path& source,const Gro2PrefixCutV1& expected,const Path& destination) {
  if (!valid(source,expected) || !valid(destination,expected) ||
      source.parent_path()==destination.parent_path()) return std::nullopt;
  File input(::open(source.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC));
  struct stat origin{},folder{},original_folder{},installed{},after{};
  std::vector<std::uint8_t> bytes;
  if (input.fd<0 || ::flock(input.fd,LOCK_SH|LOCK_NB)!=0 ||
      ::fstat(input.fd,&origin)!=0 || !bound(origin,{expected.device,expected.inode}) ||
      !read_checked(input.fd,source,origin,expected,bytes)) return std::nullopt;

  const auto parent=destination.parent_path();
  File dir(::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  if (dir.fd<0 || ::fstat(dir.fd,&folder)!=0 ||
      ::stat(source.parent_path().c_str(),&original_folder)!=0 ||
      (folder.st_dev==original_folder.st_dev && folder.st_ino==original_folder.st_ino))
    return std::nullopt;
  // Never reuse a writable inode. Only the creator has a writable handle
  // in the reserved store. Keep failures for inspection, never overwrite.
  File output(::openat(dir.fd,destination.filename().c_str(),
      O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0000));
  if (output.fd<0 || ::flock(output.fd,LOCK_EX|LOCK_NB)!=0 ||
      !runtime::journal_write_exact_v1(output.fd,bytes.data(),bytes.size()) ||
      ::fchmod(output.fd,0400)!=0 || ::fsync(output.fd)!=0 ||
      ::fstat(output.fd,&installed)!=0 || installed.st_nlink!=1 ||
      ::fchflags(output.fd,installed.st_flags|UF_IMMUTABLE)!=0 ||
      ::fsync(output.fd)!=0 || ::fstat(output.fd,&installed)!=0 ||
      !output.close_writer() || ::fsync(dir.fd)!=0) return std::nullopt;
  Gro2ProtectedPayloadV1 receipt{destination,
      {static_cast<std::uint64_t>(folder.st_dev),folder.st_ino},expected,installed};
  if (!verify_gro2_protected_payload_v1(receipt,expected) ||
      ::fstat(input.fd,&after)!=0 || !stable(origin,after) ||
      ::lstat(source.c_str(),&after)!=0 || !stable(origin,after)) return std::nullopt;
  return receipt;
}
#else
std::optional<Gro2ProtectedPayloadV1> publish_gro2_protected_payload_v1(
    const std::filesystem::path&,const Gro2PrefixCutV1&,const std::filesystem::path&) {
  return std::nullopt;
}
bool verify_gro2_protected_payload_v1(const Gro2ProtectedPayloadV1&,const Gro2PrefixCutV1&) {
  return false;
}
#endif

Gro2PayloadWatchV1::~Gro2PayloadWatchV1() {
  for (int fd:{queue_,file_,directory_}) if (fd>=0) ::close(fd);
#if defined(__APPLE__)
  for (int fd:covered_) ::close(fd);
#endif
}

std::unique_ptr<Gro2PayloadWatchV1> Gro2PayloadWatchV1::bind(
    const Gro2ProtectedPayloadV1& receipt,const Gro2PrefixCutV1& expected) {
#if defined(__APPLE__)
  if (!valid(receipt.path,expected)) return {};
  std::unique_ptr<Gro2PayloadWatchV1> watch(new Gro2PayloadWatchV1);
  watch->origin_=expected;
  watch->owner_=::getpid();
  watch->queue_=::kqueue();
  if (watch->queue_<0 || ::fcntl(watch->queue_,F_SETFD,FD_CLOEXEC)<0) return {};
  watch->directory_=::open(receipt.path.parent_path().c_str(),
      O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  struct stat directory{},file{};
  if (watch->directory_<0 || ::fstat(watch->directory_,&directory)!=0 ||
      !bound(directory,receipt.directory)) return {};
  watch->file_=::openat(watch->directory_,receipt.path.filename().c_str(),
      O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
  if (watch->file_<0 || ::fstat(watch->file_,&file)!=0 || !stable(receipt.installed,file))
    return {};
  struct kevent registrations[2]{};
  constexpr auto invalid=NOTE_DELETE|NOTE_RENAME|NOTE_REVOKE|NOTE_ATTRIB;
  EV_SET(&registrations[0],watch->directory_,EVFILT_VNODE,EV_ADD|EV_ENABLE,invalid,0,nullptr);
  EV_SET(&registrations[1],watch->file_,EVFILT_VNODE,EV_ADD|EV_ENABLE,
         invalid|NOTE_WRITE|NOTE_EXTEND|NOTE_LINK,0,nullptr);
  if (::kevent(watch->queue_,registrations,2,nullptr,0,nullptr)!=0 ||
      !verify_gro2_protected_payload_v1(receipt,expected) || !watch->unchanged()) return {};
  return watch;
#else
  (void)receipt;
  (void)expected;
  return {};
#endif
}

bool Gro2PayloadWatchV1::matches_replica(const Gro2SegmentArchiveV1& archive) const noexcept {
  if (!archive.packed_bytes || archive.segments.size()!=1) return false;
  const auto& replica=archive.segments.front();
  return origin_.device==replica.file.device && origin_.inode==replica.file.inode &&
         origin_.byte_cut==archive.packed_bytes && origin_.sha256==replica.sha256;
}

bool Gro2PayloadWatchV1::cover(const std::filesystem::path& path,
                                const Gro2PrefixCutV1& expected) {
#if defined(__APPLE__)
  if (!unchanged() || !valid(path,expected)) return false;
  File input(::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  struct stat before{};
  if (input.fd<0 || ::fstat(input.fd,&before)!=0 ||
      !bound(before,{expected.device,expected.inode})) return false;
  struct kevent registration{};
  EV_SET(&registration,input.fd,EVFILT_VNODE,EV_ADD|EV_ENABLE,
         NOTE_DELETE|NOTE_RENAME|NOTE_REVOKE|NOTE_ATTRIB|NOTE_WRITE|NOTE_EXTEND|NOTE_LINK,0,nullptr);
  std::vector<std::uint8_t> bytes;
  if (::kevent(queue_,&registration,1,nullptr,0,nullptr)!=0 ||
      !read_checked(input.fd,path,before,expected,bytes) || !unchanged()) return false;
  covered_.push_back(input.fd);
  input.fd=-1;
  return true;
#else
  (void)path;
  (void)expected;
  return false;
#endif
}

bool Gro2PayloadWatchV1::unchanged() const noexcept {
#if defined(__APPLE__)
  if (runtime::HotPathIoScopeV1::active() || owner_!=::getpid() || queue_<0) return false;
  pollfd check{queue_,POLLIN,0};
  return ::poll(&check,1,0)==0;
#else
  return false;
#endif
}
} // namespace gtrader::ems

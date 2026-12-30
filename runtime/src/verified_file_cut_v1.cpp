#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <new>
#include <span>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::runtime {
namespace {
bool same_file(int fd,const std::filesystem::path& path) {
  struct stat opened{},named{};
  return ::fstat(fd,&opened)==0 && ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}

bool same_snapshot(const struct stat& before,const struct stat& after) {
  if (before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size) return false;
#ifdef __APPLE__
  return before.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec &&
      before.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec &&
      before.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec &&
      before.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec;
#else
  return before.st_mtim.tv_sec==after.st_mtim.tv_sec &&
      before.st_mtim.tv_nsec==after.st_mtim.tv_nsec &&
      before.st_ctim.tv_sec==after.st_ctim.tv_sec &&
      before.st_ctim.tv_nsec==after.st_ctim.tv_nsec;
#endif
}
}

std::optional<VerifiedFileCutV1> verified_file_cut_v1(
    const std::filesystem::path& path,
    const VerifiedFileCutOptionsV1& options) {
  if (HotPathIoScopeV1::active() || path.empty() ||
      path.native().find('\0')!=std::string::npos) return std::nullopt;
  struct stat candidate{};
  if (::lstat(path.c_str(),&candidate)!=0 || !S_ISREG(candidate.st_mode))
    return std::nullopt;
  // A FIFO can replace the checked path before open. Never wait for a writer.
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY);
  if (fd<0) return std::nullopt;
  struct stat before{};
  if (::fstat(fd,&before)!=0 || !S_ISREG(before.st_mode) ||
      candidate.st_dev!=before.st_dev || candidate.st_ino!=before.st_ino ||
      before.st_size<0 || !same_file(fd,path)) {
    ::close(fd);
    return std::nullopt;
  }
  const auto size=static_cast<std::uint64_t>(before.st_size);
  const auto length=options.prefix_size.value_or(size);
  const std::array<std::uint64_t,4> identity{
      static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),size,0};
  if (length>size || (options.expected_identity_and_size &&
      !std::equal(options.expected_identity_and_size->begin(),
                  options.expected_identity_and_size->end(),identity.begin()))) {
    ::close(fd);
    return std::nullopt;
  }
  // Recovery scans the same large files on both sides of several authority
  // callbacks. Batch reads without retaining bytes or adding a large stack
  // frame. Small cuts and allocation failures keep the original read size.
  constexpr std::size_t batch=64*1024;
  std::array<std::uint8_t,8192> small;
  std::unique_ptr<std::uint8_t[]> buffer;
  if (length>=batch) buffer.reset(new(std::nothrow) std::uint8_t[batch]);
  const auto block=buffer ? std::span{buffer.get(),batch} : std::span<std::uint8_t>{small};
  JournalCrc32V1 crc;
  for (std::uint64_t at=0;at<length;) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(block.size(),length-at));
    std::size_t done=0;
    while (done<count) {
      const auto n=::pread(fd,block.data()+done,count-done,
                           static_cast<off_t>(at+done));
      if (n<0 && errno==EINTR) continue;
      if (n<=0) {
        ::close(fd);
        return std::nullopt;
      }
      done+=static_cast<std::size_t>(n);
    }
    crc.update({block.data(),count});
    at+=count;
  }
  struct stat after{};
  const bool stable=::fstat(fd,&after)==0 && same_snapshot(before,after) &&
      same_file(fd,path);
  ::close(fd);
  if (!stable) return std::nullopt;
  return VerifiedFileCutV1{identity[0],identity[1],length,crc.value(),size};
}
}

#include "gro2_history_verifier_v1.hpp"
#include <algorithm>
#include <cerrno>
#include <unistd.h>
#include <poll.h>
#if defined(__APPLE__)
#include <fcntl.h>
#include <sys/event.h>
#include <sys/param.h>
#elif defined(__linux__)
#include <sys/inotify.h>
#endif

namespace gtrader::ems::detail {
#if defined(__linux__) || defined(__APPLE__)
HistoryVeto::Watch::~Watch() {
  if (fd>=0) ::close(fd);
#if defined(__APPLE__)
  for (const auto& entry:files) if (entry.file>=0) ::close(entry.file);
#endif
}
#endif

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

// Register before the first byte. Never include the mutable WAL or cuts.
bool HistoryVeto::watch(int fd) {
#if defined(__linux__)
  if (!changes) {
    changes.reset(new Watch(::inotify_init1(IN_NONBLOCK|IN_CLOEXEC)));
    if (changes->get()<0) return false;
  }
#elif defined(__APPLE__)
  if (!changes) return true;
#else
  (void)fd;
  return true;
#endif
#if defined(__linux__) || defined(__APPLE__)
  if (changes->get()<0) return false;
  changes->failed=true;
  changes->failed=!changes->add(fd);
  return !changes->failed;
#endif
}

#if defined(__linux__) || defined(__APPLE__)
bool HistoryVeto::Watch::add(int input_fd) {
#if defined(__linux__)
  const auto path="/proc/self/fd/"+std::to_string(input_fd);
  return ::inotify_add_watch(fd,path.c_str(),
      IN_MODIFY|IN_ATTRIB|IN_MOVE_SELF|IN_DELETE_SELF)>=0;
#elif defined(__APPLE__)
  struct stat input{},pinned{};
  if (::fstat(input_fd,&input)!=0 || !S_ISREG(input.st_mode) ||
      input.st_nlink!=1) return false;
  for (const auto& entry:files)
    if (entry.device==input.st_dev && entry.inode==input.st_ino) return entry.file>=0;
  // A dup would retain the old source's exclusive flock during handoff.
  // Instead hold an event-only open of the identical inode, registered
  // before the caller reads any payload. Never re-arm a queued event.
  char path[MAXPATHLEN]{};
  if (::fcntl(input_fd,F_GETPATH,path)!=0) return false;
  files.push_back({input.st_dev,input.st_ino,-1});
  auto& entry=files.back();
  entry.file=::open(path,O_EVTONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
  if (entry.file<0 || ::fstat(entry.file,&pinned)!=0 ||
      pinned.st_dev!=input.st_dev || pinned.st_ino!=input.st_ino ||
      pinned.st_nlink!=1 || pinned.st_size!=input.st_size || !same_times(input,pinned))
    return false;
  struct kevent change{};
  EV_SET(&change,entry.file,EVFILT_VNODE,EV_ADD|EV_ENABLE,
         NOTE_DELETE|NOTE_RENAME|NOTE_REVOKE|NOTE_ATTRIB|NOTE_WRITE|NOTE_EXTEND|NOTE_LINK,0,nullptr);
  return ::kevent(fd,&change,1,nullptr,0,nullptr)==0;
#endif
}
#endif

// Notifications can only veto a byte-verified observation. Never consume
// an event: an overflow, lost watch or poll error also invalidates it.
bool HistoryVeto::no_changes() const noexcept {
#if defined(__linux__) || defined(__APPLE__)
  if (changes) {
    if (changes->get()<0) return false;
    pollfd check{changes->get(),POLLIN,0};
    return ::poll(&check,1,0)==0;
  }
#endif
  return true;
}

void HistoryCustody::record(const std::filesystem::path& path,const struct stat& snapshot) {
  files.push_back({path,snapshot});
}

bool HistoryCustody::same_coverage(const HistoryCustody& next) const noexcept {
  // Scans enumerate the catalog, files and markers in canonical order.
  // A different set, binding or stamp requires independent recovery.
  return absent_seal==next.absent_seal &&
      std::equal(files.begin(),files.end(),next.files.begin(),next.files.end(),
          [](const File& a,const File& b) {
            return a.path==b.path && a.snapshot.st_dev==b.snapshot.st_dev &&
                a.snapshot.st_ino==b.snapshot.st_ino && a.snapshot.st_size==b.snapshot.st_size &&
                a.snapshot.st_nlink==b.snapshot.st_nlink && same_times(a.snapshot,b.snapshot);
          });
}

bool HistoryCustody::matches() const noexcept {
  const bool files_match=std::all_of(files.begin(),files.end(),[](const auto& file) {
    struct stat named{};
    return ::lstat(file.path.c_str(),&named)==0 &&
           file.snapshot.st_dev==named.st_dev && file.snapshot.st_ino==named.st_ino &&
           file.snapshot.st_size==named.st_size && same_times(file.snapshot,named) &&
           file.snapshot.st_nlink==named.st_nlink;
  });
  struct stat seal{};
  return files_match && (absent_seal.empty() ||
      (::lstat(absent_seal.c_str(),&seal)!=0 && errno==ENOENT));
}

int Gro2HistoryVerifierV1::notification_fd() const noexcept {
#if defined(__linux__) || defined(__APPLE__)
  if (!revoked_ && mode_==Mode::NotifiedFull && custody_ && custody_->veto.changes)
    return custody_->veto.changes->get();
#endif
  return -1;
}

HistoryCustody* Gro2HistoryVerifierV1::start_scan() {
#if defined(__linux__) || defined(__APPLE__)
  if (mode_==Mode::NotifiedFull
#if defined(__linux__)
      || mode_==Mode::WatchedFull
#endif
      ) {
    if (!custody_) {
      custody_.emplace();
#if defined(__APPLE__)
      auto& watch=custody_->veto.changes;
      watch.reset(new HistoryVeto::Watch(::kqueue()));
      if (watch->get()>=0 && ::fcntl(watch->get(),F_SETFD,FD_CLOEXEC)<0) {
        ::close(watch->fd);
        watch->fd=-1;
      }
#endif
    }
    custody_->files.clear();
    custody_->absent_seal.clear();
    return &*custody_;
  }
#endif
  return nullptr;
}

bool Gro2HistoryVerifierV1::unchanged() const noexcept {
  if (revoked_) return false;
  if (mode_==Mode::NotifiedFull)
    return notification_fd()>=0 && custody_->no_changes();
  if (mode_==Mode::Patrol)
    return custody_ && custody_->no_changes() && std::chrono::steady_clock::now()<expires_;
#if defined(__linux__)
  if (mode_==Mode::WatchedFull)
    return custody_ && custody_->veto.changes && custody_->no_changes();
#endif
  return true;
}

bool Gro2HistoryVerifierV1::renew(std::uint64_t generation,Deadline until,
                                  HistoryCustody&& scan) {
  full_read();
  if (revoked_ || mode_!=Mode::Patrol || generation!=generation_ ||
      scan.files.empty() || scan.absent_seal.empty() ||
#if defined(__linux__)
      !scan.veto.changes ||
#endif
      (custody_ && !custody_->same_coverage(scan)) || !scan.matches() ||
      (custody_ && !unchanged()) || !scan.no_changes() ||
      std::chrono::steady_clock::now()>=until) return revoke();
  custody_=std::move(scan);
  expires_=until;
  return true;
}

bool Gro2HistoryVerifierV1::select(std::uint64_t generation,bool eligible,
    std::uint64_t active_base,std::optional<std::uint64_t> ready_offset) noexcept {
  full_read();
  if (generation!=generation_ || !audited() || !unchanged()) return revoke();
  selected_=eligible && (!ready_offset || *ready_offset>=active_base);
  return true;
}

bool Gro2HistoryVerifierV1::confirm() noexcept {
  if (!selected_ || !unchanged() || !custody_->matches()) return revoke();
  return true;
}

std::optional<HistoryVeto> Gro2HistoryVerifierV1::retire() noexcept {
  revoke();
  if (!custody_) return std::nullopt;
  auto old=std::move(custody_->veto);
  custody_.reset();
  return old;
}
} // namespace gtrader::ems::detail

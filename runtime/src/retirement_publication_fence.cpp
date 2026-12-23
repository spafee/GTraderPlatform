#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <cerrno>
#include <array>
#include <fcntl.h>
#include <pthread.h>
#include <pwd.h>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gtrader::runtime {
namespace {
struct HeldLock {
  pid_t pid{};
  int descriptor{-1};
  unsigned depth{};
};
thread_local HeldLock held;
pthread_mutex_t descriptors_mutex=PTHREAD_MUTEX_INITIALIZER;
int active_descriptors[1024]{};
std::size_t active_count{};
void before_fork() { ::pthread_mutex_lock(&descriptors_mutex); }
void after_fork_parent() { ::pthread_mutex_unlock(&descriptors_mutex); }
void after_fork_child() {
  for (std::size_t i=0;i<active_count;++i) ::close(active_descriptors[i]);
  active_count=0;
  held={::getpid(),-1,0};
  ::pthread_mutex_unlock(&descriptors_mutex);
}
struct AtForkRegistration {
  AtForkRegistration() {
    if (::pthread_atfork(before_fork,after_fork_parent,after_fork_child)!=0)
      std::terminate();
  }
} at_fork_registration;
std::string lock_path() {
  struct passwd entry{},*resolved{};
  std::array<char,16384> buffer{};
  if (::getpwuid_r(::getuid(),&entry,buffer.data(),buffer.size(),
                   &resolved)!=0 || !resolved || !entry.pw_dir ||
      entry.pw_dir[0]!='/')
    throw std::runtime_error("retirement fence home unavailable");
  const std::string directory=std::string(entry.pw_dir)+"/.gtrader-sim";
  if (::mkdir(directory.c_str(),S_IRWXU)!=0 && errno!=EEXIST)
    throw std::runtime_error("retirement fence directory unavailable");
  struct stat info{};
  if (::lstat(directory.c_str(),&info)!=0 || !S_ISDIR(info.st_mode) ||
      info.st_uid!=::getuid() || (info.st_mode&077)!=0)
    throw std::runtime_error("retirement fence directory identity changed");
  return directory+"/retirement.lock";
}
void reset_after_fork() {
  const auto current=::getpid();
  if (held.pid==current) return;
  if (held.descriptor>=0) ::close(held.descriptor);
  held={current,-1,0};
}
bool same_lock_file(int descriptor,const std::string& path) {
  struct stat opened{},named{};
  return ::fstat(descriptor,&opened)==0 &&
      ::lstat(path.c_str(),&named)==0 &&
      S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      opened.st_uid==::getuid() && (opened.st_mode&077)==0;
}
void close_registered(int descriptor) {
  ::pthread_mutex_lock(&descriptors_mutex);
  bool found=false;
  for (std::size_t i=0;i<active_count;++i) {
    if (active_descriptors[i]!=descriptor) continue;
    active_descriptors[i]=active_descriptors[--active_count];
    found=true;
    break;
  }
  if (!found) std::terminate();
  ::close(descriptor);
  ::pthread_mutex_unlock(&descriptors_mutex);
}
int open_registered(const std::string& path) {
  ::pthread_mutex_lock(&descriptors_mutex);
  const int descriptor=::open(path.c_str(),
      O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,S_IRUSR|S_IWUSR);
  if (descriptor<0) {
    ::pthread_mutex_unlock(&descriptors_mutex);
    throw std::runtime_error("retirement fence open failed");
  }
  if (active_count==1024) {
    ::close(descriptor);
    ::pthread_mutex_unlock(&descriptors_mutex);
    throw std::runtime_error("retirement fence capacity exceeded");
  }
  active_descriptors[active_count++]=descriptor;
  ::pthread_mutex_unlock(&descriptors_mutex);
  return descriptor;
}
} // namespace

BaselineRefreshWindowV1::BaselineRefreshWindowV1(Use use) {
  const auto path=lock_path()+".refresh";
  const int fd=open_registered(path);
  const int mode=use==Use::Trading ? LOCK_SH : LOCK_EX;
  int result;
  do {
    result=::flock(fd,mode|LOCK_NB);
  } while (result!=0 && errno==EINTR);
  if (result!=0) {
    const int error=errno;
    close_registered(fd);
    if (error==EWOULDBLOCK || error==EAGAIN) return;
    throw std::runtime_error("baseline scheduling lock failed");
  }
  struct stat info{};
  if (!same_lock_file(fd,path) || ::fstat(fd,&info)!=0 || info.st_nlink!=1 || info.st_size!=0) {
    close_registered(fd);
    throw std::runtime_error("baseline scheduling file changed");
  }
  descriptor_=fd;
}

BaselineRefreshWindowV1::~BaselineRefreshWindowV1() {
  if (acquired()) close_registered(descriptor_);
}

RetirementPublicationFenceV1::RetirementPublicationFenceV1(pid_t owner_pid)
    :owner_pid_(::getpid()) {
  if (owner_pid!=owner_pid_)
    throw std::runtime_error("durable writer inherited across fork");
  reset_after_fork();
  if (held.depth) { ++held.depth; return; }
  const auto path=lock_path();
  const int descriptor=open_registered(path);
  while (::flock(descriptor,LOCK_EX)!=0) {
    if (errno==EINTR) continue;
    close_registered(descriptor);
    throw std::runtime_error("retirement fence lock failed");
  }
  if (!same_lock_file(descriptor,path)) {
    close_registered(descriptor);
    throw std::runtime_error("retirement fence identity changed");
  }
  held.descriptor=descriptor;
  held.depth=1;
}

RetirementPublicationFenceV1::~RetirementPublicationFenceV1() {
  if (owner_pid_!=::getpid()) return;
  if (!held.depth) std::terminate();
  if (--held.depth==0) {
    close_registered(held.descriptor);
    held.descriptor=-1;
  }
}

} // namespace gtrader::runtime

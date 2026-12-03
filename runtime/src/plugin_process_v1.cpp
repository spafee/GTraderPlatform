#include <gtrader/runtime/plugin_process_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/plugin_sha256_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace gtrader::runtime {
namespace {
constexpr std::uint32_t kMaxPayload=4096;

bool trusted_file(const char* path,bool executable) noexcept {
  struct stat info{};
  return path && path[0]=='/' && ::lstat(path,&info)==0 &&
      S_ISREG(info.st_mode) &&
      (info.st_uid==::geteuid() || info.st_uid==0) &&
      (info.st_mode&022)==0 &&
      (!executable || (info.st_mode&S_IXUSR)!=0);
}

bool reap(pid_t child,int* status=nullptr) noexcept {
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::milliseconds(100);
  int observed{};
  for (;;) {
    const auto result=::waitpid(child,&observed,WNOHANG);
    if (result==child) {
      if (status) *status=observed;
      return true;
    }
    if (result<0 && errno==ECHILD) return true;
    if (result<0 && errno!=EINTR) return false;
    if (std::chrono::steady_clock::now()>=deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

void terminate(pid_t child) noexcept {
  (void)::kill(-child,SIGKILL);
  (void)::kill(child,SIGKILL);
}

std::optional<std::vector<std::uint8_t>> invoke(
    const char* helper,const char* module,PluginCapabilityV1 capability,
    const std::array<std::uint8_t,32>& expected_digest,
    std::span<const std::uint8_t> input,std::uint32_t output_capacity,
    std::chrono::milliseconds timeout,pid_t& pending_child) {
  const auto deadline=std::chrono::steady_clock::now()+timeout;
  constexpr char digits[]="0123456789abcdef";
  std::string hex(input.size()*2,'0');
  for (std::size_t i=0;i<input.size();++i) {
    hex[i*2]=digits[input[i]>>4];
    hex[i*2+1]=digits[input[i]&15];
  }
  std::string high=std::to_string(capability.high);
  std::string low=std::to_string(capability.low);
  std::string limit=std::to_string(output_capacity);
  std::array<char,65> digest_hex{};
  for (std::size_t i=0;i<expected_digest.size();++i) {
    digest_hex[i*2]=digits[expected_digest[i]>>4];
    digest_hex[i*2+1]=digits[expected_digest[i]&15];
  }
  int pipe_fds[2]{};
#ifdef __linux__
  if (::pipe2(pipe_fds,O_CLOEXEC)!=0) return {};
#else
  if (::pipe(pipe_fds)!=0) return {};
#endif
  const int read_fd=::fcntl(pipe_fds[0],F_DUPFD_CLOEXEC,3);
  const int write_fd=::fcntl(pipe_fds[1],F_DUPFD_CLOEXEC,3);
  ::close(pipe_fds[0]);
  ::close(pipe_fds[1]);
  if (read_fd<0 || write_fd<0) {
    if (read_fd>=0) ::close(read_fd);
    if (write_fd>=0) ::close(write_fd);
    return {};
  }
  pipe_fds[0]=read_fd;
  pipe_fds[1]=write_fd;
  auto close_fds=[&] { ::close(pipe_fds[0]); ::close(pipe_fds[1]); };
  if (::fcntl(pipe_fds[0],F_SETFL,O_NONBLOCK)<0) {
    close_fds(); return {};
  }
  posix_spawn_file_actions_t actions{};
  posix_spawnattr_t attr{};
  if (::posix_spawn_file_actions_init(&actions)!=0) { close_fds(); return {}; }
  if (::posix_spawnattr_init(&attr)!=0) {
    ::posix_spawn_file_actions_destroy(&actions);
    close_fds(); return {};
  }
  bool setup=::posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,
                 "/dev/null",O_RDONLY,0)==0 &&
             ::posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,
                 "/dev/null",O_WRONLY,0)==0 &&
             ::posix_spawn_file_actions_adddup2(&actions,pipe_fds[1],
                 STDOUT_FILENO)==0 &&
             ::posix_spawn_file_actions_addclose(&actions,pipe_fds[0])==0 &&
             ::posix_spawn_file_actions_addclose(&actions,pipe_fds[1])==0;
  short flags=POSIX_SPAWN_SETPGROUP;
#ifdef __APPLE__
  flags|=POSIX_SPAWN_CLOEXEC_DEFAULT;
#elif !defined(__GLIBC__)
  setup=false;
#endif
  setup=setup && ::posix_spawnattr_setflags(&attr,flags)==0 &&
      ::posix_spawnattr_setpgroup(&attr,0)==0;
#ifdef __GLIBC__
#if __GLIBC_PREREQ(2,34)
  setup=setup && ::posix_spawn_file_actions_addclosefrom_np(&actions,3)==0;
#else
  setup=false;
#endif
#endif
  std::array<char*,8> args{const_cast<char*>(helper),const_cast<char*>(module),
      high.data(),low.data(),hex.data(),limit.data(),digest_hex.data(),nullptr};
  char* empty_environment[]={nullptr};
  pid_t child{};
  const auto spawned=setup ? ::posix_spawn(&child,helper,&actions,&attr,
      args.data(),empty_environment) : EINVAL;
  ::posix_spawnattr_destroy(&attr);
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(pipe_fds[1]);
  if (spawned!=0) { ::close(pipe_fds[0]); return {}; }
  std::array<std::uint8_t,kMaxPayload+1> reply{};
  std::size_t used{};
  bool eof=false,exited=false,invalid=false;
  int status{};
  while (std::chrono::steady_clock::now()<deadline && !invalid &&
      !(eof&&exited)) {
    if (!eof) {
      const auto count=::read(pipe_fds[0],reply.data()+used,
          output_capacity+1-used);
      if (count>0) {
        used+=static_cast<std::size_t>(count);
        if (used>output_capacity) invalid=true;
      } else if (count==0) eof=true;
      else if (errno!=EAGAIN && errno!=EINTR) invalid=true;
    }
    if (!exited) {
      const auto waited=::waitpid(child,&status,WNOHANG);
      if (waited==child) exited=true;
      else if (waited<0 && errno!=EINTR) invalid=true;
    }
    if (!invalid && !(eof&&exited)) {
      pollfd pfd{pipe_fds[0],POLLIN|POLLHUP,0};
      (void)::poll(&pfd,1,5);
    }
  }
  ::close(pipe_fds[0]);
  if (invalid || !eof || !exited) {
    terminate(child);
    if (!exited && !reap(child)) pending_child=child;
    return {};
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status)!=0) return {};
  return std::vector<std::uint8_t>(reply.begin(),reply.begin()+used);
}
}

PluginProcessV1::~PluginProcessV1() noexcept {
  if (pending_child_) {
    terminate(pending_child_);
    (void)reap(pending_child_);
  }
}

std::optional<std::vector<std::uint8_t>> PluginProcessV1::run_pinned(
    const char* helper_path,const char* module_path,
    PluginCapabilityV1 capability,
    const std::array<std::uint8_t,32>& expected_helper_digest,
    const std::array<std::uint8_t,32>& expected_module_digest,
    std::span<const std::uint8_t> input,
    std::uint32_t output_capacity,std::chrono::milliseconds timeout) noexcept {
  if (HotPathIoScopeV1::active() || !trusted_file(helper_path,true) ||
      std::all_of(expected_helper_digest.begin(),expected_helper_digest.end(),
          [](std::uint8_t byte) { return byte==0; })) return {};
  const int fd=::open(helper_path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return {};
  std::array<std::uint8_t,32> observed{};
  struct stat opened{},named{};
  const bool matches=plugin_sha256_fd_v1(fd,observed) &&
      observed==expected_helper_digest && ::fstat(fd,&opened)==0 &&
      ::lstat(helper_path,&named)==0 && S_ISREG(named.st_mode) &&
      opened.st_dev==named.st_dev && opened.st_ino==named.st_ino &&
      trusted_file(helper_path,true);
  ::close(fd);
  if (!matches) return {};
  return run(helper_path,module_path,capability,expected_module_digest,input,
      output_capacity,timeout);
}

std::optional<std::vector<std::uint8_t>> PluginProcessV1::run(
    const char* helper_path,const char* module_path,
    PluginCapabilityV1 capability,
    const std::array<std::uint8_t,32>& expected_digest,
    std::span<const std::uint8_t> input,
    std::uint32_t output_capacity,std::chrono::milliseconds timeout) noexcept {
  if (HotPathIoScopeV1::active() || !trusted_file(helper_path,true) ||
      !trusted_file(module_path,false) || input.empty() ||
      input.size()>kMaxPayload || !output_capacity ||
      output_capacity>kMaxPayload || timeout<=std::chrono::milliseconds(0) ||
      timeout>std::chrono::seconds(5)) return {};
  if (std::all_of(expected_digest.begin(),expected_digest.end(),
      [](std::uint8_t byte) { return byte==0; })) return {};
  if (pending_child_) {
    if (!reap(pending_child_)) return {};
    pending_child_=0;
  }
  try {
    return invoke(helper_path,module_path,capability,expected_digest,input,
        output_capacity,timeout,pending_child_);
  } catch (...) { return {}; }
}

} // namespace gtrader::runtime

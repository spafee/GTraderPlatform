#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <algorithm>
#include <chrono>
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

namespace gtrader::strategy_sim {
namespace {
constexpr auto kTimeout=std::chrono::seconds(2);
static_assert(static_cast<std::uint32_t>(contracts::Side::Buy)==GTRADER_QUOTE_SIGNAL_BUY);
static_assert(static_cast<std::uint32_t>(contracts::Side::Sell)==GTRADER_QUOTE_SIGNAL_SELL);

bool trusted_file(const std::filesystem::path& path,bool executable) noexcept {
  if (!path.is_absolute() || path.native().find('\0')!=std::string::npos)
    return false;
  struct stat info{};
  if (::lstat(path.c_str(),&info)!=0 || !S_ISREG(info.st_mode) ||
      (info.st_uid!=::geteuid() && info.st_uid!=0) || (info.st_mode&022)!=0)
    return false;
  return !executable || (info.st_mode&S_IXUSR)!=0;
}

bool reap(pid_t pid,int* final_status=nullptr) noexcept {
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
  int status{};
  for (;;) {
    const auto done=::waitpid(pid,&status,WNOHANG);
    if (done==pid) {
      if (final_status) *final_status=status;
      return true;
    }
    if (done<0 && errno==ECHILD) return false;
    if (std::chrono::steady_clock::now()>=deadline) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  errno=EAGAIN;
  return false;
}

std::optional<bool> invoke(const std::filesystem::path& helper,
    const std::filesystem::path& plugin,const gtrader_quote_signal_input_v1& input,
    const QuoteSignalArtifactRequirementV1& artifact,pid_t& pending_child) {
  const auto deadline=std::chrono::steady_clock::now()+kTimeout;
  std::array<std::string,8> numbers{
      std::to_string(input.side),std::to_string(input.sequence),
      std::to_string(input.evaluation_time_ns),std::to_string(input.bid_ticks),
      std::to_string(input.ask_ticks),std::to_string(input.threshold_ticks),
      std::to_string(input.bid_lots),std::to_string(input.ask_lots)};
  int fds[2]{};
#ifdef __linux__
  if (::pipe2(fds,O_CLOEXEC)!=0) return {};
#else
  if (::pipe(fds)!=0) return {};
#endif
  // Reserve descriptors above stdio even if the embedding host closed 0, 1 or 2.
  const int read_fd=::fcntl(fds[0],F_DUPFD_CLOEXEC,3);
  const int write_fd=::fcntl(fds[1],F_DUPFD_CLOEXEC,3);
  ::close(fds[0]);
  ::close(fds[1]);
  if (read_fd<0 || write_fd<0) {
    if (read_fd>=0) ::close(read_fd);
    if (write_fd>=0) ::close(write_fd);
    return {};
  }
  fds[0]=read_fd;
  fds[1]=write_fd;
  auto close_fds=[&] { ::close(fds[0]); ::close(fds[1]); };
  if (::fcntl(fds[0],F_SETFL,O_NONBLOCK)<0) {
    close_fds(); return {};
  }
  posix_spawn_file_actions_t actions{};
  posix_spawnattr_t attr{};
  if (::posix_spawn_file_actions_init(&actions)!=0) { close_fds(); return {}; }
  if (::posix_spawnattr_init(&attr)!=0) {
    ::posix_spawn_file_actions_destroy(&actions); close_fds(); return {};
  }
  bool setup=::posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,
                 "/dev/null",O_RDONLY,0)==0 &&
             ::posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,
                 "/dev/null",O_WRONLY,0)==0 &&
             ::posix_spawn_file_actions_adddup2(&actions,fds[1],STDOUT_FILENO)==0 &&
             ::posix_spawn_file_actions_addclose(&actions,fds[0])==0 &&
             ::posix_spawn_file_actions_addclose(&actions,fds[1])==0;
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
  std::array<char,65> expected_hex{};
  if (artifact.require_sha256) {
    constexpr char digits[]="0123456789abcdef";
    for (std::size_t i=0;i<32;++i) {
      expected_hex[i*2]=digits[(*artifact.expected_sha256)[i]>>4];
      expected_hex[i*2+1]=digits[(*artifact.expected_sha256)[i]&15];
    }
  }
  std::array<char*,12> args{};
  args[0]=const_cast<char*>(helper.c_str());
  args[1]=const_cast<char*>(plugin.c_str());
  for (std::size_t i=0;i<numbers.size();++i) args[i+2]=numbers[i].data();
  if (artifact.require_sha256) args[10]=expected_hex.data();
  pid_t pid{};
  char* empty_environment[]={nullptr};
  const int spawned=setup ? ::posix_spawn(&pid,helper.c_str(),&actions,&attr,
      args.data(),empty_environment) : EINVAL;
  ::posix_spawnattr_destroy(&attr);
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(fds[1]);
  if (spawned!=0) { ::close(fds[0]); return {}; }
  std::array<char,4> reply{};
  std::size_t used{};
  bool eof=false,exited=false,invalid=false,external_reaped=false;
  int status{};
  while (std::chrono::steady_clock::now()<deadline && !invalid && !(eof&&exited)) {
    const auto count=::read(fds[0],reply.data()+used,reply.size()-used);
    if (count>0) { used+=static_cast<std::size_t>(count); if (used==reply.size()) invalid=true; }
    else if (count==0) eof=true;
    else if (errno!=EAGAIN && errno!=EINTR) invalid=true;
    if (!exited) {
      siginfo_t child{};
      if (::waitid(P_PID,static_cast<id_t>(pid),&child,
                   WEXITED|WNOHANG|WNOWAIT)==0) {
        if (child.si_pid==pid) exited=true;
      } else if (errno==ECHILD) {
        external_reaped=true;
        invalid=true;
      } else if (errno!=EINTR) invalid=true;
    }
    if (!invalid && !(eof&&exited)) {
      if (eof) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      } else {
        pollfd pfd{fds[0],POLLIN|POLLHUP,0};
        (void)::poll(&pfd,1,5);
      }
    }
  }
  ::close(fds[0]);
  if (!external_reaped) {
    if (invalid || !eof || !exited) {
      (void)::kill(-pid,SIGKILL);
      (void)::kill(pid,SIGKILL);
    }
    if (!reap(pid,&status)) {
      if (errno!=ECHILD) pending_child=pid;
      return {};
    }
  }
  if (invalid || external_reaped || !eof || !exited ||
      !WIFEXITED(status) || WEXITSTATUS(status)!=0 ||
      used!=3 || reply[0]!='Q' || reply[1]!='1') return {};
  if (reply[2]=='Y') return true;
  if (reply[2]=='N') return false;
  return {};
}
}

QuoteSignalPluginV1::~QuoteSignalPluginV1() {
  if (pending_child_) (void)reap(pending_child_);
}

std::unique_ptr<QuoteSignalPluginV1> QuoteSignalPluginV1::load(
    const std::filesystem::path& trusted_path,
    const std::filesystem::path& trusted_helper_path,
    QuoteSignalArtifactRequirementV1 artifact) noexcept {
  if (runtime::HotPathIoScopeV1::active() ||
      !trusted_file(trusted_path,false) || !trusted_file(trusted_helper_path,true))
    return {};
  if (artifact.require_sha256) {
#ifndef GTRADER_PLUGIN_SHA256_AVAILABLE
    return {};
#endif
    if (!artifact.expected_sha256 ||
        std::all_of(artifact.expected_sha256->begin(),
            artifact.expected_sha256->end(),
            [](std::uint8_t byte) { return byte==0; })) return {};
  } else if (artifact.expected_sha256) {
    return {};
  }
  try {
    return std::unique_ptr<QuoteSignalPluginV1>(
        new QuoteSignalPluginV1(trusted_path,trusted_helper_path,
            std::move(artifact)));
  } catch (...) { return {}; }
}

std::optional<bool> QuoteSignalPluginV1::evaluate(
    const NormalizedTopOfBookV1& quote,const StrategyIntentConfigV1& config,
    std::uint64_t evaluation_time_ns) noexcept {
  if (runtime::HotPathIoScopeV1::active() ||
      !trusted_file(plugin_path_,false) || !trusted_file(helper_path_,true)) return {};
  if (pending_child_) {
    if (!reap(pending_child_) && errno!=ECHILD) return {};
    pending_child_=0;
  }
  const gtrader_quote_signal_input_v1 input{
      sizeof(gtrader_quote_signal_input_v1),static_cast<std::uint32_t>(config.side),
      quote.sequence,evaluation_time_ns,quote.bid_ticks,quote.ask_ticks,
      config.threshold_ticks,quote.bid_lots,quote.ask_lots};
  try { return invoke(helper_path_,plugin_path_,input,artifact_,pending_child_); }
  catch (...) { return {}; }
}

} // namespace gtrader::strategy_sim

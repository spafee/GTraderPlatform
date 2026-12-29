#pragma once
#include "controller_v1.hpp"
#include "supervisor_v1.hpp"
#include <cerrno>
#include <poll.h>
#include <sys/mman.h>
#include <sys/wait.h>

namespace {
namespace daily_app {
// The simulated receiver and owner run in separate processes. Bound the
// complete packet (including partial reads/writes), not each individual byte.
struct Disconnected : std::runtime_error { using std::runtime_error::runtime_error; };
inline thread_local U timeout_ms=5000;
void nonblocking(int fd) {
  const int flags=::fcntl(fd,F_GETFL);
  require(flags>=0 && ::fcntl(fd,F_SETFL,flags|O_NONBLOCK)>=0,"pipe mode");
}
template<bool write,class Bytes> void transfer(int fd,Bytes bytes) {
  const auto until=Clock::now()+std::chrono::milliseconds(timeout_ms);
  while (!bytes.empty()) {
    require(Clock::now()<until,"owner pipe timeout");
    ssize_t n;
    if constexpr (write) n=::write(fd,bytes.data(),bytes.size());
    else n=::read(fd,bytes.data(),bytes.size());
    if (n>0) {
      require(Clock::now()<until,"owner pipe timeout");
      bytes=bytes.subspan(n);
      continue;
    }
    if (n==0 || errno==EPIPE) throw Disconnected("owner pipe closed");
    require(errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK,"owner pipe error");
    const auto left=std::chrono::ceil<std::chrono::milliseconds>(until-Clock::now()).count();
    require(left>0,"owner pipe timeout");
    pollfd item{fd,write ? POLLOUT : POLLIN,0};
    const int result=::poll(&item,1,int(left));
    require(result>0 || (result<0 && errno==EINTR),"owner pipe timeout");
  }
}
template<class T> void send_packet(int fd,const T& value) {
  static_assert(std::is_trivially_copyable_v<T>);
  transfer<true>(fd,std::as_bytes(std::span{&value,1}));
}
template<class T> T receive_packet(int fd) {
  static_assert(std::is_trivially_copyable_v<T>);
  T value{};
  transfer<false>(fd,std::as_writable_bytes(std::span{&value,1}));
  return value;
}

struct OwnerProcess {
  pid_t pid;
  int commands,replies;
  bool joined{};
  int wait() {
    const auto until=Clock::now()+std::chrono::milliseconds(timeout_ms);
    for (;;) {
      int status{};
      const auto result=::waitpid(pid,&status,WNOHANG);
      if (result==pid) { joined=true;return status; }
      require((result==0 || errno==EINTR) && Clock::now()<until,"owner exit timeout");
      std::this_thread::sleep_for(1ms);
    }
  }
  ~OwnerProcess() {
    ::close(commands);
    ::close(replies);
    if (!joined) {
      ::kill(pid,SIGKILL);
      while (::waitpid(pid,nullptr,0)<0 && errno==EINTR) {}
    }
  }
};

struct Guard {
  SupervisorV1 supervisor;
  using Cause=SupervisorV1::Cause;
  using Files=std::vector<std::pair<Path,runtime::VerifiedFileCutV1>>;
  Guard(S& owner,const Path& dir,const DailyOptions& policy,Files files={},
        std::function<bool()> history={})
      :supervisor(owner,dir,{10,policy.silence_ms,200,2,policy.min_disk,
          [pins=std::move(files),history=std::move(history)] {
            for (const auto& [path,file]:pins) {
              struct stat st{};
              if (::lstat(path.c_str(),&st) || !S_ISREG(st.st_mode) ||
                  U(st.st_dev)!=file.device || U(st.st_ino)!=file.inode ||
                  st.st_size<0 || U(st.st_size)!=file.file_size) return false;
            }
            return !history || history();
          },1000}) {
    check(true);
  }
  void check(bool force=false) {
    require(supervisor.poll(force) && !supervisor.blocked(),"daily supervisor blocked");
    // Stall starts a standby. Keep the ordinary session high-watermark and
    // fail closed on a failed switch or loss of evidence.
    for (auto reason:{Cause::Writer,Cause::Disk,Cause::Isolated,Cause::CopyLost,Cause::Stalled})
      if (supervisor.reason(reason).active && (reason!=Cause::Stalled || supervisor.failures()))
        throw std::runtime_error("daily storage unavailable "+std::string(SupervisorV1::names[std::size_t(reason)]));
  }
};

// One owner publishes immutable business rows. No pointers, account grants,
// receiver channels or executable commands are stored in this mapping.
// The receiver independently tracks calls applied to the original counters.
class Flight {
  using Image=S::Source::Image;
  static_assert(std::atomic<U>::is_always_lock_free);
  struct State {
    std::atomic<U> committed{},busy{1},turn{},failed_at{};
    std::atomic<U> cuts[2]{},latest{};
    std::atomic<U> device{},inode{},synced{};
  };
  U bytes_;
  State* state_;
  std::span<Image> rows_;
public:
  explicit Flight(U capacity):bytes_(sizeof(State)+capacity*sizeof(Image)) {
    require(capacity && capacity<=(SIZE_MAX-sizeof(State))/sizeof(Image),"flight size");
    auto* p=::mmap(nullptr,bytes_,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANON,-1,0);
    require(p!=MAP_FAILED,"flight allocation");
    state_=new(p) State;
    rows_={new(state_+1) Image[capacity],std::size_t(capacity)};
  }
  Flight(const Flight&)=delete;
  ~Flight() { ::munmap(state_,bytes_); }
  // Executed only by the existing asynchronous writer. Observe the open
  // descriptor, never a pathname sampled for the first time after death.
  runtime::JournalCommitIoV1 writer() {
    return {state_,nullptr,[](void* context,int fd) noexcept {
      auto& s=*static_cast<State*>(context);
      if (::fsync(fd)) return -1;
      struct stat st{};
      if (::fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<=0 ||
          U(st.st_size)<s.synced.load()) return -1;
      s.device.store(U(st.st_dev));
      s.inode.store(U(st.st_ino));
      s.synced.store(U(st.st_size));
      return 0;
    }};
  }
  bool intact(const Path& path,bool mandatory=false) const {
    const auto bytes=state_->synced.load();
    if (!bytes) return !mandatory;
    struct stat st{};
    return !::lstat(path.c_str(),&st) && S_ISREG(st.st_mode) && st.st_size>0 &&
        U(st.st_dev)==state_->device.load() && U(st.st_ino)==state_->inode.load() &&
        U(st.st_size)>=bytes;
  }
  void begin() { state_->busy.store(1); }
  void commit(const S::Source& src,U i,U from,U end,U every) {
    const U n=src.mirror(rows_,state_->committed.load()).value();
    state_->committed.store(n);
    state_->turn.store(i);
    if (every && i<end && (i-from)%every==0) state_->latest.store(n);
    if (i==from+(end-from)/2 && i<end) state_->cuts[0].store(n);
    if (i==end-std::max<U>(1,(end-from)/10) && i<end) state_->cuts[1].store(n);
    state_->busy.store(0);
  }
  U latest() const { return state_->latest.load(); }
  U cut(U index) const { return state_->cuts[index].load(); }
  bool complete(U count) const { return !state_->busy.load() && state_->turn.load()==count; }
  void interrupt() {
    state_->failed_at.store(elapsed_ns());
    ::raise(SIGKILL);
  }
  U interrupted_at() const { return state_->failed_at.load(); }
  auto image(U end=0) const {
    const U n=state_->committed.load();
    require(n && end<=n,"unpublished flight");
    return std::span<const Image>(rows_.first(end ? end : n));
  }
};

// The dead writer may have stopped halfway through a frame. Require every
// surviving byte to match and pin the original identity through activation.
runtime::VerifiedFileCutV1 check_writer(const Path& writer,const Path& image) {
  const auto file=runtime::verified_file_cut_v1(writer).value();
  require(file.length && file.length<=std::filesystem::file_size(image),"missing writer evidence");
  std::ifstream a(writer,std::ios::binary),b(image,std::ios::binary);
  std::array<char,32768> left,right;
  for (auto n=file.length;n;) {
    const auto part=std::min<U>(n,left.size());
    require(a.read(left.data(),part) && b.read(right.data(),part) &&
            std::equal(left.begin(),left.begin()+part,right.begin()),"writer conflict");
    n-=part;
  }
  require(a.peek()==EOF && runtime::verified_file_cut_v1(writer)==file,"writer changed");
  return file;
}
}
}

#pragma once
#include "controller_v1.hpp"
#include "supervisor_v1.hpp"
#include <cerrno>
#include <cstring>
#include <sys/socket.h>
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

// The immutable handoff and retired days use the same cold file checks.
// Reading timestamps never replaces the full proof required for restart.
using Metadata=std::array<U,8>;
std::optional<Metadata> sealed_metadata(const Path& path) {
  if (runtime::HotPathIoScopeV1::active()) return {};
  struct stat st{};
  if (::lstat(path.c_str(),&st) || !S_ISREG(st.st_mode) || st.st_size<=0) return {};
#ifdef __APPLE__
  const auto changed=st.st_ctimespec,modified=st.st_mtimespec;
#else
  const auto changed=st.st_ctim,modified=st.st_mtim;
#endif
  return Metadata{U(st.st_dev),U(st.st_ino),U(st.st_size),U(st.st_nlink),
                  U(changed.tv_sec),U(changed.tv_nsec),U(modified.tv_sec),U(modified.tv_nsec)};
}

struct Guard {
  SupervisorV1 supervisor;
  S& session;
  const Placement* placement;
  using Cause=SupervisorV1::Cause;
  struct Pin {
    Path path;
    runtime::VerifiedFileCutV1 file;
    Metadata stamp;
    Pin(Path name,runtime::VerifiedFileCutV1 cut)
        :path(std::move(name)),file(cut),stamp(sealed_metadata(path).value()) {
      require(stamp[0]==file.device && stamp[1]==file.inode && stamp[2]==file.file_size,
              "changed handoff file");
    }
    bool intact() const { return sealed_metadata(path)==stamp; }
    bool current() const {
      const std::array identity{file.device,file.inode,file.file_size};
      return intact() && runtime::verified_file_cut_v1(path,{{},identity})==file && intact();
    }
  };
  using Files=std::vector<Pin>;
  Guard(S& owner,const Path& dir,const DailyOptions& policy,Files files={},
        std::function<bool()> history={},const Placement* placement=nullptr)
      :supervisor(owner,dir,{10,policy.silence_ms,200,2,policy.min_disk,
          [pins=std::move(files),history=std::move(history)] {
            for (const auto& pin:pins) if (!pin.intact()) return false;
            return !history || history();
          },1000}),session(owner),placement(placement) {}
  void check(bool force=false) {
    auto standby=[this](U segment,const Path& file) {
      auto start=[&] { return session.standby(segment,file); };
      return placement ? placement->launch_worker(start) : start();
    };
    require(supervisor.poll(force,standby) && !supervisor.blocked(),"daily supervisor blocked");
    // Stall starts a standby. Keep the ordinary session high-watermark and
    // fail closed on a failed switch or loss of evidence.
    for (auto reason:{Cause::Writer,Cause::Disk,Cause::Isolated,Cause::CopyLost,Cause::Stalled})
      if (supervisor.reason(reason).active && (reason!=Cause::Stalled || supervisor.failures()))
        throw std::runtime_error("daily storage unavailable "+std::string(SupervisorV1::names[std::size_t(reason)]));
  }
};

// One descriptor per owner, queued by the archive worker after its first
// successful sync. The kernel keeps the original inode alive even if the owner dies
// and its path is unlinked. Neither trading nor revocation waits for it.
class WriterIdentity {
  int sockets_[2],original_=-1;
  struct Packet {
    char tag{};
    iovec data{&tag,1};
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
    msghdr message{};
    Packet() {
      message.msg_iov=&data;
      message.msg_iovlen=1;
      message.msg_control=control;
      message.msg_controllen=sizeof(control);
    }
  };
public:
  WriterIdentity() { require(!::socketpair(AF_UNIX,SOCK_DGRAM,0,sockets_),"writer socket"); }
  WriterIdentity(const WriterIdentity&)=delete;
  ~WriterIdentity() {
    for (int fd:sockets_) ::close(fd);
    if (original_>=0) ::close(original_);
  }
  void publish(int fd) noexcept {
    Packet p;
    auto* h=CMSG_FIRSTHDR(&p.message);
    h->cmsg_level=SOL_SOCKET;
    h->cmsg_type=SCM_RIGHTS;
    h->cmsg_len=CMSG_LEN(sizeof(fd));
    std::memcpy(CMSG_DATA(h),&fd,sizeof(fd));
    // A missing descriptor bars crash recovery without changing the write.
    (void)::sendmsg(sockets_[1],&p.message,MSG_DONTWAIT);
  }
  runtime::VerifiedFileCutOptionsV1 expected() {
    Packet p;
    require(original_<0 && ::recvmsg(sockets_[0],&p.message,MSG_DONTWAIT)==1 &&
            !(p.message.msg_flags&(MSG_TRUNC|MSG_CTRUNC)),"missing writer identity");
    const auto* h=CMSG_FIRSTHDR(&p.message);
    require(h && h->cmsg_level==SOL_SOCKET && h->cmsg_type==SCM_RIGHTS &&
            h->cmsg_len==CMSG_LEN(sizeof(int)),"invalid writer identity");
    std::memcpy(&original_,CMSG_DATA(h),sizeof(original_));
    struct stat st{};
    require(!::fstat(original_,&st) && S_ISREG(st.st_mode) && st.st_size>0,"writer identity");
    return {{},std::array{U(st.st_dev),U(st.st_ino),U(st.st_size)}};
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
    std::atomic<U> device{},inode{},synced{},fixture_sync_entered{};
  };
  U bytes_;
  State* state_;
  WriterIdentity identity_;
  bool transfer_{};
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
  runtime::VerifiedFileCutOptionsV1 expected_writer() { return identity_.expected(); }
  runtime::JournalCommitIoV1 writer(bool transfer) {
    transfer_=transfer;
    return {this,nullptr,[](void* context,int fd) noexcept {
      auto& flight=*static_cast<Flight*>(context);
      auto& s=*flight.state_;
      if (::fsync(fd)) return -1;
      struct stat st{};
      if (::fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<=0 ||
          U(st.st_size)<s.synced.load()) return -1;
      if (!s.synced.load() && flight.transfer_) flight.identity_.publish(fd);
      s.device.store(U(st.st_dev));
      s.inode.store(U(st.st_ino));
      s.synced.store(U(st.st_size));
      return 0;
    }};
  }
  bool confirmed() const { return state_->synced.load()!=0; }
  bool fixture_sync_entered() const { return state_->fixture_sync_entered.load()!=0; }
  // Used only instead of the first sync in the before-sync fault fixture.
  // Publish entry after write(), but never an identity or a successful sync.
  int hold_fixture_sync() noexcept {
    state_->fixture_sync_entered.store(1);
    const auto deadline=Clock::now()+5s;
    while (!interrupted_at() && Clock::now()<deadline)
      std::this_thread::sleep_for(1ms);
    return -1;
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
runtime::VerifiedFileCutV1 check_writer(const Path& writer,const Path& image,
                                       runtime::VerifiedFileCutOptionsV1 expected={}) {
  const auto verified=runtime::verified_file_cut_v1(writer,expected);
  require(bool(verified),"writer identity");
  const auto file=*verified;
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

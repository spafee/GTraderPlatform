#include <gtrader/ems/gro2_process_store_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <libproc.h>
#include <sys/random.h>
#endif

namespace gtrader::ems {
namespace {
using Clock=std::chrono::steady_clock;
using Word=std::uint64_t;
using Digest=std::array<std::uint8_t,32>;
using Cut=Gro2ContinuationCutV1;
using Plan=Gro2PlanStatusV1;
using Ready=Gro2ReadyStatusV1;
using Unknown=Gro2UnknownStatusV1;
constexpr auto frame_bytes=Gro2FrameV1{}.size();
constexpr int channel=0,lease=3;
constexpr auto timeout=std::chrono::seconds(60);
std::atomic<pid_t> enabled{};

// Private same-image protocol. Fixed-size, pointer-free, padding-free objects.
// Each reply binds the entire request. Each request binds the previous reply,
// including its retained cut. No addressable listener or reconnect operation.
enum class Op : Word { Open=1,Healthy,Retained,Plan,Version,Evidence,Ready,Unknown,Rotate };
constexpr Word tip_session=0x4732503100000002ULL;
constexpr Word readers_session=0x4732503100000003ULL;
constexpr Word reserved_session=0x4732503100000004ULL;
struct Session {
  Word magic{0x4732503100000001ULL},supervisor{},worker{};
  Digest nonce{};
  bool operator==(const Session&) const = default;
};
using Path=std::array<char,PATH_MAX>;
struct Bootstrap {
  Session session{};
  Path source{},continuation{},archive{},witness{},manifest{},store{};
  Gro2ArchiveFileIdV1 directory{},catalog{},marker{},manifest_id{},store_id{},witness_id{};
  Gro2PrefixCutV1 prefix{};
  Gro2ArchiveSegmentV1 segment{},empty{};
  Word segment_frames{},packed_bytes{},active_frames{};
  Cut initial{};
  // Keep the original wire layout. Session magic pins the append protocol.
  struct { Word cluster_id{},port{}; Digest nonce{}; Word archive_window_ms{}; } quorum{};
  Word quorum_genesis{};
  Digest checksum{};
};
struct Request {
  Session session{};
  Digest previous{};
  Word sequence{},operation{},key{};
  Gro2FrameV1 frame{};
  std::array<std::uint8_t,4> reserved{};
  Digest checksum{};
};
struct Reply {
  Digest request{};
  Word status{},generation{},ready_offset{},unknown_offset{},audit_expiry_ns{};
  Cut cut{};
  Gro2FrameV1 ready{},unknown{};
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  Gro2ReadMetricsV1 reads{};
  Gro2WriteMetricsV1 writes{};
#endif
  Digest checksum{};
};

template<typename T>
bool hash(const T& packet,Digest& digest) noexcept {
  static_assert(std::has_unique_object_representations_v<T> &&
                std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>);
  static_assert(offsetof(T,checksum)+sizeof(Digest)==sizeof(T));
  return runtime::plugin_sha256_bytes_v1(
      {reinterpret_cast<const std::uint8_t*>(&packet),offsetof(T,checksum)},digest);
}
bool equal(const Cut& a,const Cut& b) noexcept {
  static_assert(std::has_unique_object_representations_v<Cut>);
  return std::memcmp(&a,&b,sizeof(a))==0;
}
bool put(Path& out,const std::filesystem::path& path) {
  const auto& s=path.native();
  if (!path.is_absolute() || path.lexically_normal()!=path ||
      s.size()>=out.size() || s.find('\0')!=s.npos) return false;
  std::copy(s.begin(),s.end(),out.begin());
  return true;
}
bool encode(Bootstrap& b,const Gro2WriterRetirementV1& r,
            const Gro2ContinuationManifestReceiptV1& m,bool parallel) {
  const auto& s=r.snapshot;
  const auto& a=s.archive;
  // Bind the format to every request and reply, including bootstrap.
  if (m.initial.witnessed_tip) {
    if (!s.quorum.cluster_id || s.quorum.archive_window_ms) return false;
    b.session.magic=parallel ? readers_session : tip_session;
  } else if (parallel) return false;
  if (!m.witness || s.witness_path!=m.witness->path || !a.packed_bytes ||
      a.segments.size()!=1 || s.continuation_bytes!=0 ||
      !put(b.source,s.source_path) || !put(b.continuation,s.continuation_path) ||
      !put(b.archive,a.path) || !put(b.witness,s.witness_path) ||
      !put(b.manifest,m.path) || !put(b.store,m.initial.path)) return false;
  b.directory=a.directory;
  b.catalog=a.catalog;
  b.prefix=a.source;
  b.segment=a.segments.front();
  b.segment_frames=a.segment_frames;
  b.packed_bytes=a.packed_bytes;
  b.empty=s.continuation;
  b.active_frames=s.active_segment_frames;
  b.marker=r.marker;
  b.manifest_id=m.file;
  b.store_id=m.initial.file;
  b.witness_id=m.witness->file;
  b.initial=m.initial.initial;
  if (s.quorum.reserved_append) {
    if (!parallel || !m.initial.witnessed_tip) return false;
    b.session.magic=reserved_session;
  }
  b.quorum={s.quorum.cluster_id,s.quorum.port,s.quorum.nonce,s.quorum.archive_window_ms};
  b.quorum_genesis=m.quorum_genesis;
  if (bool(s.quorum.cluster_id)!=bool(m.quorum_genesis)) return false;
  return true;
}
bool decode(const Bootstrap& b,Gro2WriterRetirementV1& r,
            Gro2ContinuationManifestReceiptV1& m) {
  for (auto p:{&b.source,&b.continuation,&b.archive,&b.witness,&b.manifest,&b.store})
    if (p->back()!=0) return false;
  auto& s=r.snapshot;
  s.source_path=b.source.data();
  s.continuation_path=b.continuation.data();
  s.witness_path=b.witness.data();
  s.archive={b.archive.data(),b.directory,b.catalog,b.prefix,b.segment_frames,
             {b.segment},b.packed_bytes};
  s.continuation=b.empty;
  s.active_segment_frames=b.active_frames;
  r.marker=b.marker;
  m={b.manifest.data(),b.manifest_id,{b.store.data(),b.store_id,b.initial},
     Gro2StorageWitnessReceiptV1{s.witness_path,b.witness_id}};
  const bool reserved=b.session.magic==reserved_session;
  const bool parallel=reserved || b.session.magic==readers_session;
  m.initial.witnessed_tip=parallel || b.session.magic==tip_session;
  s.quorum={b.quorum.cluster_id,b.quorum.port,b.quorum.nonce,b.quorum.archive_window_ms,reserved};
  m.quorum_genesis=b.quorum_genesis;
  Bootstrap check{};
  check.session=b.session;
  return encode(check,r,m,parallel) && hash(check,check.checksum) && check.checksum==b.checksum;
}

struct Fd {
  int value{-1};
  Fd()=default;
  explicit Fd(int fd):value(fd) {}
  Fd(const Fd&)=delete;
  Fd& operator=(const Fd&)=delete;
  void reset() noexcept { if (value>=0) ::close(value); value=-1; }
  ~Fd() { reset(); }
};
bool prepare(int fd) noexcept {
#if defined(__APPLE__)
  const int on=1;
  if (::setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&on,sizeof(on))!=0) return false;
#endif
  return ::fcntl(fd,F_SETFD,FD_CLOEXEC)==0;
}
bool transfer(int fd,bool sending,void* data,std::size_t left,Clock::time_point end) noexcept {
  auto* p=static_cast<std::uint8_t*>(data);
  while (left) {
    const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(end-Clock::now());
    if (ms.count()<=0) return false;
    pollfd event{fd,static_cast<short>(sending ? POLLOUT : POLLIN),0};
    const int rc=::poll(&event,1,static_cast<int>(ms.count()));
    if (rc<0 && errno==EINTR) continue;
    if (rc<=0 || (event.revents & (POLLERR|POLLHUP|POLLNVAL)) ||
        !(event.revents & event.events)) return false;
    const auto n=sending ? ::send(fd,p,left,MSG_DONTWAIT|MSG_NOSIGNAL) :
                           ::recv(fd,p,left,MSG_DONTWAIT);
    if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
    if (n<=0) return false;
    p+=n;
    left-=static_cast<std::size_t>(n);
  }
  return true;
}
template<typename T>
bool send_packet(int fd,T& packet,Clock::time_point end) noexcept {
  return hash(packet,packet.checksum) && transfer(fd,true,&packet,sizeof(T),end);
}
template<typename T>
bool read_packet(int fd,T& packet,Clock::time_point end) noexcept {
  Digest digest{};
  return transfer(fd,false,&packet,sizeof(T),end) &&
      hash(packet,digest) && digest==packet.checksum;
}
bool identity(int fd,const Gro2ContinuationManifestReceiptV1& m) noexcept {
  struct stat info{},named{};
  return ::fstat(fd,&info)==0 && ::lstat(m.path.c_str(),&named)==0 &&
      S_ISREG(info.st_mode) && info.st_nlink==1 && info.st_dev==named.st_dev &&
      info.st_ino==named.st_ino && static_cast<Word>(info.st_dev)==m.file.device &&
      static_cast<Word>(info.st_ino)==m.file.inode;
}

bool spawn(int socket,int manifest,pid_t& pid) noexcept {
  // Duplicate above both destinations so this also works with closed stdio.
  Fd input(::fcntl(socket,F_DUPFD_CLOEXEC,4)),lock(::fcntl(manifest,F_DUPFD_CLOEXEC,4));
  if (input.value<0 || lock.value<0) return false;
#if defined(__APPLE__)
  char image[PATH_MAX]{};
  std::uint32_t size=sizeof(image);
  if (_NSGetExecutablePath(image,&size)!=0) return false;
#else
  char image[]="/proc/self/exe";
#endif
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attr;
  if (::posix_spawn_file_actions_init(&actions)!=0) return false;
  if (::posix_spawnattr_init(&attr)!=0) {
    ::posix_spawn_file_actions_destroy(&actions);
    return false;
  }
  bool ok=::posix_spawn_file_actions_adddup2(&actions,input.value,channel)==0 &&
      ::posix_spawn_file_actions_adddup2(&actions,lock.value,lease)==0 &&
      ::posix_spawn_file_actions_addopen(&actions,1,"/dev/null",O_WRONLY,0)==0 &&
      ::posix_spawn_file_actions_addopen(&actions,2,"/dev/null",O_WRONLY,0)==0;
#if defined(__APPLE__)
  ok=ok && ::posix_spawnattr_setflags(&attr,POSIX_SPAWN_CLOEXEC_DEFAULT)==0;
#elif defined(__GLIBC__)
#if __GLIBC_PREREQ(2,34)
  ok=ok && ::posix_spawn_file_actions_addclosefrom_np(&actions,4)==0;
#else
  ok=false;
#endif
#else
  ok=false;
#endif
  char mode[]="--gro2-storage-child-v1";
  char* argv[]{image,mode,nullptr};
  char* env[]{nullptr};
  pid_t child{};
  if (ok) ok=::posix_spawn(&child,image,&actions,&attr,argv,env)==0;
  ::posix_spawnattr_destroy(&attr);
  ::posix_spawn_file_actions_destroy(&actions);
  if (ok) pid=child;
  return ok;
}

#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
Word cpu() noexcept {
  struct timespec t{};
  if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&t)!=0) return 0;
  return static_cast<Word>(t.tv_sec)*1000000000ULL+t.tv_nsec;
}
#endif
std::optional<Gro2RecordV1> record(const Gro2FrameV1& bytes,Word id,Gro2KindV1 kind) {
  auto decoded=decode_gro2(bytes);
  if (!decoded || decoded->fields[0]!=id || decoded->kind!=kind) return std::nullopt;
  return decoded;
}

// Parent and worker share the host monotonic clock. The checksum covers
// the expiry as well as the generation and committed cut.
Word clock_ns(Clock::time_point at) noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count();
}
} // namespace

struct detail::Gro2StorageWorkerV1 {
  Gro2ContinuationManifestV1& manifest;
  const std::filesystem::path& manifest_path;
  bool guarded;
  Word window_ms;
  Clock::time_point expires{},next_audit{};
  Word audits{},audited_bytes{};
  std::optional<Gro2ContinuationCutStoreV1> store{};
  std::optional<Gro2WalV1> wal{};
  Word generation{},sync_ns{};
  int sync(int fd) noexcept {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    const auto begin=Clock::now();
    const int result=::fsync(fd);
    const int saved=errno;
    sync_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
    errno=saved;
    return result;
#else
    return ::fsync(fd);
#endif
  }
  bool open() {
    auto selected=manifest.latest();
    if (!selected) return false;
    generation=selected->chain.sealed.size();
    store.emplace(selected->store);
    const auto latest=store->latest();
    if (!latest) return false;
    Gro2ContinuationWriterV1 writer{selected->chain.retirement,*latest,
        [this](const Cut& cut) { return store && store->retain(cut); },
        std::move(selected->chain.sealed)};
    if (!manifest.bind_writer(writer,*store)) return false;
    wal.emplace(std::move(writer),[this](int fd){ return sync(fd); });
    return wal->healthy();
  }
  bool rotate() {
    if (generation>=SIZE_MAX) return false;
    const auto next=gro2_manifest_cut_path_v1(manifest_path,generation+1);
    struct stat info{};
    if (::lstat(next.c_str(),&info)==0 || errno!=ENOENT) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    begin_gro2_rotation_timing_v1();
#endif
    const auto seal=seal_gro2_continuation_v1(*store,*wal);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1::Seal);
#endif
    if (!seal || !manifest.recover_rotated_writer(store,wal,
        [this](int fd){ return sync(fd); },{},&*seal)) return false;
    const auto selected=manifest.latest();
    if (!selected || selected->chain.sealed.size()!=generation+1 || !wal || !wal->healthy())
      return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1::Bind);
#endif
    ++generation;
    return true;
  }
  bool timely() {
    if (!window_ms || Clock::now()<expires) return true;
    wal->quarantine_archive();
    return false;
  }

  // A publication may already hold the fence while waiting on this socket.
  // First block recovery, then wake the caller before taking the fence.
  bool idle_fault() {
    wal->block_archive_reopen();
    ::shutdown(channel,SHUT_RDWR);
    const runtime::RetirementPublicationFenceV1 publication;
    wal->quarantine_archive();
    return false;
  }

  // Schedule complete scans independently of the request rate. There is
  // one serialized storage owner, including while the client is idle. A
  // stale or incomplete scan cannot renew an expired generation.
  bool audit(bool fresh_generation=false) {
    if (!window_ms) return true;
    const auto start=Clock::now();
    if (!fresh_generation && start<next_audit && start<expires) return true;
    const auto deadline=start+std::chrono::milliseconds(window_ms);
    Word payload{};
    if (!guarded || (!fresh_generation && start>=expires) ||
        !wal->audit_archive(generation,payload,deadline) ||
        (!fresh_generation && Clock::now()>=expires) || Clock::now()>=deadline) {
      if (!fresh_generation) return idle_fault();
      wal->quarantine_archive();
      return false;
    }
    expires=deadline;
    next_audit=start+std::chrono::milliseconds(window_ms/5);
    if (!fresh_generation) {
      ++audits;
      audited_bytes+=payload;
    }
    return true;
  }

  bool retained(Reply& reply,const Gro2WalV1::ActiveRead* read=nullptr) {
    if (read) {
      // An active Plan, Healthy or committed append arrives with its full WAL
      // comparison bracketed by two complete, selected cut reads.
      // No callback, mutation or other request intervenes before this reply.
      // Still read witness / manifest / witness and check both files last.
      if (!manifest.witness_matches(read->cut)) return false;
      const auto final=wal->active_read_custody(*store,generation);
      if (!final || !read->matches(*final)) return false;
      reply.cut=read->cut;
    } else {
      const auto latest=store->latest();
      const bool verified=latest && manifest.witness_matches(*latest);
      // Retained, evidence and rotation have no final ActiveRead.
      // A concurrent cut error must not hide a queued archive fault.
      if (guarded && !wal->archive_audit_unchanged()) {
        wal->quarantine_archive();
        return false;
      }
      if (!verified) return false;
      reply.cut=*latest;
    }
    reply.generation=generation;
    if (window_ms) reply.audit_expiry_ns=clock_ns(expires);
    return timely();
  }
  bool execute(const Request& q,Reply& r,Gro2WalV1::ActiveAppend* closing) {
    switch (static_cast<Op>(q.operation)) {
      case Op::Healthy: return wal->healthy();
      case Op::Retained: return true; // retained() runs before sending any reply
      case Op::Rotate: return rotate();
      case Op::Plan: {
        Gro2RecordV1 ready;
        const auto state=wal->read_plan(q.key,ready);
        if (state==Plan::Unavailable) return false;
        r.status=static_cast<Word>(state);
        if (state==Plan::Missing) return true;
        const auto encoded=encode_gro2(ready);
        if (!encoded) return false;
        r.ready=*encoded;
        if (guarded && (!window_ms || wal->active_read_selected())) {
          // Location describes this verified reply only. G2W4 has already
          // checked the entire archive and never selects a tiered read.
          const auto found=wal->entries_.find(q.key);
          if (found==wal->entries_.end() ||
              found->second.unknown_offset.has_value()!=(state==Plan::Unknown)) return false;
          // This also excludes a sealed Ready with an active Unknown.
          if (found->second.ready_offset<wal->logical_base()) return true;
          r.ready_offset=found->second.ready_offset;
          r.unknown_offset=found->second.unknown_offset.value_or(0);
        }
        return true;
      }
      case Op::Version: {
        if (q.key>UINT16_MAX) return false;
        const auto present=wal->has_ready_version(static_cast<std::uint16_t>(q.key));
        if (!present) return false;
        r.status=*present;
        return true;
      }
      case Op::Evidence: {
        const auto evidence=wal->capture_unknown(q.key);
        if (!evidence) return false;
        const auto ready=encode_gro2(evidence->ready);
        const auto unknown=encode_gro2(evidence->unknown);
        if (!ready || !unknown) return false;
        r.ready=*ready;
        r.unknown=*unknown;
        r.ready_offset=evidence->ready_offset;
        r.unknown_offset=evidence->unknown_offset;
        return true;
      }
      case Op::Ready: {
        const auto ready=record(q.frame,q.key,Gro2KindV1::Ready);
        if (!ready) return false;
        const auto result=wal->append_ready_impl(*ready,closing);
        r.status=static_cast<Word>(result);
        return result!=Ready::IoError && result!=Ready::Unavailable;
      }
      case Op::Unknown: {
        const auto ready=record(q.frame,q.key,Gro2KindV1::Ready);
        if (!ready) return false;
        const auto result=wal->append_unknown_impl(q.key,&*ready,closing);
        r.status=static_cast<Word>(result);
        return result!=Unknown::IoError;
      }
      default: return false;
    }
  }
  bool serve(const Bootstrap& boot) {
    const auto& session=boot.session;
    const bool notified=session.magic==reserved_session;
    const auto owned=[&]{ return static_cast<Word>(::getppid())==session.supervisor; };
    Reply last{};
    last.request=boot.checksum;
    if (!open() || (guarded && (!manifest.quorum_current() || !wal->healthy())) ||
        !audit(true) || !retained(last) || !owned() ||
        !send_packet(channel,last,Clock::now()+timeout)) return false;
    for (Word seq=1;seq!=0;++seq) {
      // G2W5 continues archive patrols even without incoming requests.
      for (;;) {
        if (!owned() || !audit()) return false;
        // Borrow the current generation's descriptor only for this wait.
        // Never consume an event, even when an RPC is also ready.
        const int veto=notified ? wal->archive_notification_fd() : -1;
        if (notified && veto<0) return idle_fault();
        pollfd pending[]{{channel,POLLIN,0},{veto,POLLIN,0}};
        const int rc=::poll(pending,notified ? 2 : 1,window_ms ? 100 : 1000);
        if (!rc || (rc<0 && errno==EINTR)) continue;
        if (notified && (rc<0 || pending[1].revents)) return idle_fault();
        if (rc<0 || !(pending[0].revents&POLLIN)) return false;
        break;
      }
      Request request{};
      if (!read_packet(channel,request,Clock::now()+timeout)) return false;
      if (!owned() || request.session!=session || request.sequence!=seq ||
          request.previous!=last.checksum || !audit()) return false;
      Reply result{};
      result.request=request.checksum;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
      reset_gro2_read_metrics_v1();
      reset_gro2_write_metrics_v1();
      const auto service_start=Clock::now();
      const auto start=cpu();
      const auto prior=manifest.quorum_transactions();
      sync_ns=0;
#endif
      // The local full observation must follow the blocking network read.
      // A mutation also checks its exact new head before returning success.
      const auto op=static_cast<Op>(request.operation);
      const bool mutation=op==Op::Ready || op==Op::Unknown || op==Op::Rotate;
      if (guarded && !mutation && !manifest.quorum_current()) return false;
      const bool eligible=op==Op::Healthy || op==Op::Plan || op==Op::Ready || op==Op::Unknown;
      if (window_ms) {
        if (!timely()) return false;
        if (!wal->select_archive_check(generation,request.key,eligible)) {
          wal->quarantine_archive();
          return false;
        }
      }
      std::optional<Gro2WalV1::ActiveRead> observation;
      if (window_ms && (op==Op::Plan || op==Op::Healthy) && wal->active_read_selected()) {
        observation=wal->active_read_custody(*store,generation);
        if (!observation) {
          wal->quarantine_archive();
          return false;
        }
      }
      std::optional<Gro2WalV1::ActiveAppend> closing;
      if (window_ms && (op==Op::Ready || op==Op::Unknown) && wal->active_read_selected())
        closing.emplace(Gro2WalV1::ActiveAppend{*store,generation,observation});
      if (!execute(request,result,closing ? &*closing : nullptr)) return false;
      if (window_ms) {
        if (!timely()) return false;
        if (op==Op::Rotate) {
          if (!audit(true)) return false;
        } else if (!wal->select_archive_check(generation,0,false)) {
          wal->quarantine_archive();
          return false;
        }
      }
      // Successful appends already observed the new authority and then
      // verified the required bytes in retain_current_cut(). A replay, refusal
      // or rotation cannot rely on that append-only postcondition.
      const bool appended=(op==Op::Ready && result.status==static_cast<Word>(Ready::Appended)) ||
          (op==Op::Unknown && result.status==static_cast<Word>(Unknown::Appended));
      if (guarded && mutation && !appended &&
          (!manifest.quorum_current() || !wal->healthy())) return false;
      if (closing && appended && !observation) {
        wal->quarantine_archive();
        return false;
      }
      if (!retained(result,observation ? &*observation : nullptr)) {
        if (observation) wal->quarantine_archive();
        return false;
      }
      if (!owned()) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
      if (op==Op::Rotate) finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1::Confirm);
      result.reads=gro2_read_metrics_v1();
      result.writes=gro2_write_metrics_v1();
      auto& reads=result.reads;
      reads.process_service_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
          Clock::now()-service_start).count();
      reads.process_requests=1;
      reads.audit_runs=audits;
      reads.audit_payload_bytes=audited_bytes;
      audits=audited_bytes=0;
      if (reads.quorum_transactions!=manifest.quorum_transactions()-prior)
        ++result.writes.measurement_errors;
      reads.process_ipc_bytes=sizeof(request)+sizeof(result);
      reads.process_read_bytes=reads.bytes_returned+reads.archive_bytes_returned;
      const auto finish=cpu();
      if (finish>=start && start) reads.process_cpu_ns=finish-start;
      else ++result.writes.measurement_errors;
      if (request.operation==static_cast<Word>(Op::Ready)) result.writes.ready_sync_ns=sync_ns;
      if (request.operation==static_cast<Word>(Op::Unknown)) result.writes.unknown_sync_ns=sync_ns;
#endif
      if (!send_packet(channel,result,Clock::now()+timeout)) return false;
      // Only the supervisor closes the channel after a negative reply.
      // Never service another command on an uncertain writer.
      if (request.operation==static_cast<Word>(Op::Unknown) &&
          result.status==static_cast<Word>(Unknown::Unavailable)) {
        pollfd closed{channel,POLLIN,0};
        ::poll(&closed,1,1000);
        return false;
      }
      last=result;
    }
    return false;
  }
};

namespace {
// Called only after the cut size and its sum with logical_base are checked.
constexpr bool valid_plan_location(const Reply& reply,bool guarded) noexcept {
  if (reply.status<static_cast<Word>(Plan::Missing) ||
      reply.status>static_cast<Word>(Plan::Unknown)) return false;
  if (!reply.ready_offset && !reply.unknown_offset) return true; // Unscoped read.
  const auto& cut=reply.cut;
  const auto end=cut.logical_base+cut.active.byte_cut;
  // Use the pinned manifest identity. within_window independently enforces
  // zero expiry for a full reader and a live deadline for a tiered reader.
  if (!guarded || reply.ready_offset<cut.logical_base ||
      reply.ready_offset%frame_bytes || reply.ready_offset>=end) return false;
  if (reply.status==static_cast<Word>(Plan::Ready)) return !reply.unknown_offset;
  return reply.status==static_cast<Word>(Plan::Unknown) &&
         reply.unknown_offset>reply.ready_offset && !(reply.unknown_offset%frame_bytes) &&
         reply.unknown_offset<end;
}

#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
static_assert([] {
  constexpr Word f=frame_bytes;
  const auto valid=[](Plan state,Word ready,Word unknown,bool guarded=true) {
    Reply r{};
    r.status=static_cast<Word>(state);
    r.cut.logical_base=2*frame_bytes;
    r.cut.active.byte_cut=2*frame_bytes;
    r.ready_offset=ready;
    r.unknown_offset=unknown;
    return valid_plan_location(r,guarded);
  };
  return valid(Plan::Missing,0,0,false) && valid(Plan::Ready,2*f,0) && valid(Plan::Unknown,2*f,3*f) &&
         !valid(Plan::Ready,2*f,0,false) && !valid(Plan::Unknown,2*f,3*f,false) &&
         !valid(Plan::Missing,2*f,0) && !valid(Plan::Ready,2*f,3*f) &&
         !valid(Plan::Ready,f,0) && !valid(Plan::Ready,2*f+1,0) && !valid(Plan::Ready,4*f,0) &&
         !valid(Plan::Unknown,2*f,0) && !valid(Plan::Unknown,2*f,2*f) && !valid(Plan::Unknown,3*f,2*f) &&
         !valid(Plan::Unknown,2*f,3*f+1) && !valid(Plan::Unknown,2*f,4*f);
}());
#endif

bool advances(const Reply& before,const Reply& after,Op op,bool guarded) noexcept {
  const auto& a=before.cut;
  const auto& b=after.cut;
  if (b.active.byte_cut>UINT64_MAX-b.logical_base || b.active.byte_cut%frame_bytes) return false;
  if (op==Op::Rotate)
    return !after.status && before.generation<UINT64_MAX &&
        after.generation==before.generation+1 && !b.active.byte_cut &&
        b.logical_base==a.logical_base+a.active.byte_cut && b.active.sha256==Digest{};
  if (before.generation!=after.generation) return false;
  if (op==Op::Ready || op==Op::Unknown) {
    const bool ready=op==Op::Ready;
    if (after.status>(ready ? static_cast<Word>(Ready::SegmentFull) :
                              static_cast<Word>(Unknown::SegmentFull))) return false;
    if (after.status==(ready ? static_cast<Word>(Ready::Appended) :
                              static_cast<Word>(Unknown::Appended))) {
      auto expected=a;
      if (expected.active.byte_cut>UINT64_MAX-frame_bytes) return false;
      expected.active.byte_cut+=frame_bytes;
      expected.active.sha256=b.active.sha256;
      return equal(expected,b);
    }
  } else if (op==Op::Plan) {
    if (!valid_plan_location(after,guarded)) return false;
  } else if (after.status>(op==Op::Version ? 1U : 0U)) return false;
  return equal(a,b);
}
} // namespace

void enable_gro2_storage_host_v1() noexcept { enabled.store(::getpid()); }

int run_gro2_storage_child_v1() noexcept {
  try {
    Bootstrap boot{};
    if (!prepare(channel) || !read_packet(channel,boot,Clock::now()+timeout) ||
        (boot.session.magic!=Session{}.magic && boot.session.magic!=tip_session &&
         boot.session.magic!=readers_session && boot.session.magic!=reserved_session) ||
        boot.session.supervisor<=1 ||
        boot.session.supervisor!=static_cast<Word>(::getppid()) ||
        boot.session.worker!=static_cast<Word>(::getpid()) || boot.session.nonce==Digest{})
      return 1;
    Gro2WriterRetirementV1 retirement;
    Gro2ContinuationManifestReceiptV1 receipt;
    if (!decode(boot,retirement,receipt) || !identity(lease,receipt)) return 1;
    // Reader lanes borrow descriptors for a single comparison. The owning
    // thread keeps the manifest lease, quorum client and publication reply.
    using ActiveReads=Gro2VerificationWorkspaceV1::ActiveReads;
    auto active=ActiveReads::Serial;
#if defined(GTRADER_GRO2_PARALLEL_ACTIVE)
    if (boot.session.magic==reserved_session) active=ActiveReads::Parallel;
#endif
    Gro2VerificationWorkspaceV1 workspace(boot.session.magic==readers_session ||
                                           boot.session.magic==reserved_session,active);
    const auto path=receipt.path;
    Gro2ContinuationManifestV1 manifest(std::move(receipt),std::move(retirement),lease);
    ::close(lease);
    detail::Gro2StorageWorkerV1 worker{manifest,path,boot.quorum_genesis!=0,boot.quorum.archive_window_ms};
    return worker.serve(boot) ? 0 : 1;
  } catch (...) { return 1; }
}

struct Gro2ProcessStoreV1::Client {
  const pid_t owner{::getpid()};
  pid_t child{-1};
  Fd socket,manifest;
  Session session{};
  Gro2ContinuationManifestReceiptV1 receipt;
  std::filesystem::path source;
  Gro2PrefixCutV1 prefix{};
  Reply last{};
  Word sequence{},window_ms{};
  bool within_window(const Reply& r) const noexcept {
    if (!window_ms) return !r.audit_expiry_ns;
    const auto now=clock_ns(Clock::now());
    return r.audit_expiry_ns>now && r.audit_expiry_ns-now<=window_ms*1000000;
  }
  std::atomic_flag busy=ATOMIC_FLAG_INIT;

  ~Client() {
    socket.reset();
    if (::getpid()!=owner || child<=0) return;
    int status{};
    // Do not release the supervisor lease before the worker is gone.
    // A tiered worker may still be latching a disconnected audit fault.
    const auto reap_deadline=Clock::now()+std::chrono::milliseconds(window_ms ? window_ms : 200);
    while (Clock::now()<reap_deadline) {
      const auto rc=::waitpid(child,&status,WNOHANG);
      if (rc==child || (rc<0 && errno!=EINTR)) return;
      ::poll(nullptr,0,2);
    }
    pid_t rc{};
    do { rc=::waitpid(child,&status,WNOHANG); } while (rc<0 && errno==EINTR);
    if (!rc) {
      ::kill(child,SIGKILL);
      while (::waitpid(child,&status,0)<0 && errno==EINTR) {}
    }
  }
  bool current(Clock::time_point end) const noexcept {
    siginfo_t status{};
    int rc{};
    do {
      rc=::waitid(P_PID,static_cast<id_t>(child),&status,WNOHANG|WNOWAIT|WEXITED);
    } while (rc<0 && errno==EINTR && Clock::now()<end);
    return rc==0 && status.si_pid==0 && identity(manifest.value,receipt) && Clock::now()<end;
  }
  bool start(const Gro2WriterRetirementV1& retirement,
             const Gro2ContinuationManifestReceiptV1& m,bool parallel) {
    Bootstrap boot{};
    if (enabled.load()!=owner || runtime::HotPathIoScopeV1::active() ||
        !encode(boot,retirement,m,parallel) ||
        ::getentropy(session.nonce.data(),session.nonce.size())!=0) return false;
    receipt=m;
    window_ms=boot.quorum.archive_window_ms;
    source=retirement.snapshot.source_path;
    prefix=retirement.snapshot.archive.source;
    manifest.value=::open(m.path.c_str(),O_NOFOLLOW|O_CLOEXEC|O_RDWR|O_NONBLOCK);
    if (manifest.value<0 || !identity(manifest.value,m) ||
        ::flock(manifest.value,LOCK_EX|LOCK_NB)!=0) return false;
    int pair[2]{};
#if defined(__APPLE__)
    constexpr int type=SOCK_STREAM;
#else
    constexpr int type=SOCK_STREAM|SOCK_CLOEXEC;
#endif
    if (::socketpair(AF_UNIX,type,0,pair)!=0) return false;
    socket.value=pair[0];
    Fd other(pair[1]);
    if (!prepare(socket.value) || !prepare(other.value) ||
        !spawn(other.value,manifest.value,child)) return false;
    other.reset();
#if defined(__APPLE__)
    char host[PROC_PIDPATHINFO_MAXSIZE]{},worker[PROC_PIDPATHINFO_MAXSIZE]{};
    struct stat a{},b{};
    if (::proc_pidpath(owner,host,sizeof(host))<=0 ||
        ::proc_pidpath(child,worker,sizeof(worker))<=0 ||
        ::stat(host,&a)!=0 || ::stat(worker,&b)!=0 ||
        a.st_ino!=b.st_ino || a.st_dev!=b.st_dev) return false;
#endif
    session.magic=boot.session.magic;
    session.supervisor=owner;
    session.worker=child;
    boot.session=session;
    const auto end=Clock::now()+timeout;
    return send_packet(socket.value,boot,end) && read_packet(socket.value,last,end) &&
        last.request==boot.checksum && !last.status && current(end) && within_window(last) &&
        last.cut.logical_base>=prefix.byte_cut && last.cut.active.byte_cut%frame_bytes==0 &&
        last.cut.active.byte_cut<=UINT64_MAX-last.cut.logical_base;
  }

  std::optional<Reply> call(Op op,Word key=0,const Gro2FrameV1& frame={}) noexcept {
    if (owner!=::getpid() || runtime::HotPathIoScopeV1::active() ||
        busy.test_and_set()) return std::nullopt;
    struct Guard {
      std::atomic_flag& flag;
      ~Guard() { flag.clear(); }
    } guard{busy};
    if (socket.value<0) return std::nullopt;
    Request q{session,last.checksum,++sequence,static_cast<Word>(op),key,frame};
    Reply r{};
    const auto end=Clock::now()+(window_ms ? std::chrono::milliseconds(window_ms) : timeout);
    if (!sequence || !identity(manifest.value,receipt)) {
      socket.reset();
      return std::nullopt;
    }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    const auto sent=Clock::now();
#endif
    const bool received=send_packet(socket.value,q,end) && read_packet(socket.value,r,end);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    const auto roundtrip=Clock::now()-sent;
#endif
    if (!received || r.request!=q.checksum || !advances(last,r,op,receipt.quorum_genesis!=0) ||
        !current(end) || !within_window(r)) {
      socket.reset();
      return std::nullopt;
    }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    auto reads=r.reads;
    reads.process_roundtrip_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        roundtrip).count();
    account_gro2_process_io_v1(reads,r.writes);
#endif
    if (op==Op::Unknown && r.status==static_cast<Word>(Unknown::Unavailable)) socket.reset();
    last=r;
    return r;
  }
};

Gro2ProcessStoreV1::Gro2ProcessStoreV1(const Gro2WriterRetirementV1& retirement,
    const Gro2ContinuationManifestReceiptV1& receipt,bool parallel_history) {
  auto client=std::make_unique<Client>();
  if (client->start(retirement,receipt,parallel_history)) client_=std::move(client);
}
Gro2ProcessStoreV1::~Gro2ProcessStoreV1()=default;

bool Gro2ProcessStoreV1::healthy() const noexcept {
  return client_ && client_->call(Op::Healthy).has_value();
}
bool Gro2ProcessStoreV1::publication_current() const noexcept {
  if (!client_ || client_->owner!=::getpid()) return false;
  if (!client_->receipt.quorum_genesis) return true;
  if (client_->socket.value<0 || runtime::HotPathIoScopeV1::active()) return false;
  pollfd state{client_->socket.value,POLLIN,0};
  return ::poll(&state,1,0)==0 && client_->within_window(client_->last);
}
bool Gro2ProcessStoreV1::completion_link_current() const noexcept {
  return client_ && client_->receipt.quorum_genesis && client_->owner==::getpid() &&
         !runtime::HotPathIoScopeV1::active() && client_->socket.value>=0 &&
         client_->current(Clock::now()+timeout) && publication_current();
}
bool Gro2ProcessStoreV1::retained() const noexcept {
  return client_ && client_->call(Op::Retained).has_value();
}
std::size_t Gro2ProcessStoreV1::generation() const noexcept {
  return client_ && client_->owner==::getpid() ? client_->last.generation : SIZE_MAX;
}
pid_t Gro2ProcessStoreV1::process_id() const noexcept {
  return client_ && client_->owner==::getpid() ? client_->child : -1;
}
bool Gro2ProcessStoreV1::rotate() {
  return client_ && client_->call(Op::Rotate).has_value();
}
Ready Gro2ProcessStoreV1::append_ready(const Gro2RecordV1& ready) {
  auto frame=encode_gro2(ready);
  if (!client_ || !frame || ready.kind!=Gro2KindV1::Ready) return Ready::Unavailable;
  const auto reply=client_->call(Op::Ready,ready.fields[0],*frame);
  return reply ? static_cast<Ready>(reply->status) : Ready::IoError;
}
Unknown Gro2ProcessStoreV1::append_unknown_if_ready(const Gro2RecordV1& expected) {
  auto frame=encode_gro2(expected);
  if (!client_ || !frame || expected.kind!=Gro2KindV1::Ready) return Unknown::Unavailable;
  const auto reply=client_->call(Op::Unknown,expected.fields[0],*frame);
  return reply ? static_cast<Unknown>(reply->status) : Unknown::IoError;
}
Plan Gro2ProcessStoreV1::read_plan(Word id,Gro2RecordV1& ready) const {
  bool active_unknown{};
  return read_plan(id,ready,active_unknown);
}
Plan Gro2ProcessStoreV1::read_plan(Word id,Gro2RecordV1& ready,bool& active_unknown) const {
  const auto state=read_plan_with_location(id,ready,active_unknown);
  active_unknown=active_unknown && state==Plan::Unknown;
  return state;
}
Plan Gro2ProcessStoreV1::read_plan_with_location(Word id,Gro2RecordV1& ready,bool& active) const {
  active=false;
  if (!client_) return Plan::Unavailable;
  const auto r=client_->call(Op::Plan,id);
  if (!r) return Plan::Unavailable;
  const auto status=static_cast<Plan>(r->status);
  if (status==Plan::Missing) return status;
  const auto decoded=record(r->ready,id,Gro2KindV1::Ready);
  if (!decoded) { client_->socket.reset(); return Plan::Unavailable; }
  ready=*decoded;
  active=r->ready_offset!=0 || r->unknown_offset!=0;
  return status;
}
std::optional<Gro2RecordV1> Gro2ProcessStoreV1::ready(Word id) const {
  Gro2RecordV1 result;
  const auto state=read_plan(id,result);
  if (state==Plan::Ready || state==Plan::Unknown) return result;
  return std::nullopt;
}
std::optional<bool> Gro2ProcessStoreV1::unknown(Word id) const {
  Gro2RecordV1 result;
  const auto state=read_plan(id,result);
  if (state==Plan::Ready || state==Plan::Unknown) return state==Plan::Unknown;
  return std::nullopt;
}
std::optional<bool> Gro2ProcessStoreV1::has_ready_version(std::uint16_t version) const {
  if (!client_) return std::nullopt;
  const auto r=client_->call(Op::Version,version);
  if (!r) return std::nullopt;
  return r->status!=0;
}
std::optional<Gro2UnknownEvidenceV1> Gro2ProcessStoreV1::capture_unknown(Word id) const {
  if (!client_) return std::nullopt;
  const auto r=client_->call(Op::Evidence,id);
  if (!r) return std::nullopt;
  const auto ready=record(r->ready,id,Gro2KindV1::Ready);
  const auto unknown=record(r->unknown,id,Gro2KindV1::Unknown);
  if (!ready || !unknown || unknown->version!=ready->version ||
      r->ready_offset>=r->unknown_offset || r->ready_offset%frame_bytes ||
      r->unknown_offset%frame_bytes || r->unknown_offset>=r->cut.logical_base+r->cut.active.byte_cut) {
    client_->socket.reset();
    return std::nullopt;
  }
  return Gro2UnknownEvidenceV1{client_->source,client_->prefix.device,client_->prefix.inode,
      r->ready_offset,r->unknown_offset,*ready,*unknown};
}
} // namespace gtrader::ems

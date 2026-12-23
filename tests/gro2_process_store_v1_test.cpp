#include <gtrader/ems/gro2_process_store_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <array>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <sys/random.h>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string_view>
#if defined(__linux__)
#include <sys/inotify.h>
#endif
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
namespace fs=std::filesystem;
namespace ems=gtrader::ems;
using Store=ems::Gro2ProcessStoreV1;
using Plan=ems::Gro2PlanStatusV1;
using Ready=ems::Gro2ReadyStatusV1;
using Unknown=ems::Gro2UnknownStatusV1;

// The test executable is also the storage child. No environment variables,
// injected descriptors or production protocol changes are needed. Each
// marker is consumed exactly once by the worker reading that particular file.
bool storage_child{};
#if defined(__linux__) && defined(__GLIBC__)
#if __GLIBC_PREREQ(2,33)
#define GTRADER_TEST_CUT_TIMESTAMPS
std::optional<struct stat> hidden_write;
#endif
#endif
int synced_witness=-1,synced_cut=-1,synced_wal=-1;
using Marker=std::array<char,160>;
Marker fault_marker(pid_t worker,const struct stat& info,const char* operation) {
  Marker path{};
  const auto n=std::snprintf(path.data(),path.size(),
      "/tmp/gro2-storage-test-%lld/%s-%llu-%llu",static_cast<long long>(worker),
      operation,static_cast<unsigned long long>(info.st_dev),
      static_cast<unsigned long long>(info.st_ino));
  assert(n>0 && static_cast<std::size_t>(n)<path.size());
  return path;
}

class Fault {
  fs::path marker_;
public:
  Fault(pid_t worker,const fs::path& target,const char* operation,
        const fs::path& trigger={},const char* phase="arm") {
    struct stat info{};
    assert(worker>0 && worker!=::getpid() && ::stat(target.c_str(),&info)==0);
    marker_=fault_marker(worker,info,operation).data();
    assert(::mkdir(marker_.parent_path().c_str(),0700)==0);
    const int fd=::open(marker_.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    assert(fd>=0 && ::close(fd)==0);
    if (!trigger.empty()) {
      assert(::stat(trigger.c_str(),&info)==0);
      const int arm=::open(fault_marker(worker,info,phase).data(),
                           O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
      assert(arm>=0 && ::close(arm)==0);
    }
  }
  void on_selection(pid_t worker,const fs::path& target,bool overwrite) const {
    struct stat info{};
    assert(::stat(target.c_str(),&info)==0);
    const int fd=::open(fault_marker(worker,info,overwrite ? "overwrite" : "selection").data(),
                        O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    assert(fd>=0 && ::close(fd)==0);
  }
  bool consumed() const { return !fs::exists(marker_); }
  ~Fault() {
    // Neither the test driver nor a different inode can satisfy this check.
    assert(consumed() && fs::remove(marker_.parent_path()));
  }
};
} // namespace

#if defined(GTRADER_TEST_CUT_TIMESTAMPS)
// Report the old timestamps on the rewritten inode. The altered bytes are
// real, but neither of the worker's two metadata checks can expose them.
static void same_tick(struct stat* info) {
  if (!hidden_write || info->st_ino!=hidden_write->st_ino ||
      info->st_dev!=hidden_write->st_dev) return;
  info->st_mtim=hidden_write->st_mtim;
  info->st_ctim=hidden_write->st_ctim;
}
extern "C" int fstat(int fd,struct stat* info) noexcept {
  using Stat=int (*)(int,struct stat*);
  static const auto real_stat=reinterpret_cast<Stat>(::dlsym(RTLD_NEXT,"fstat"));
  assert(real_stat);
  const int result=real_stat(fd,info);
  if (result==0) same_tick(info);
  return result;
}
extern "C" int lstat(const char* path,struct stat* info) noexcept {
  using Stat=int (*)(const char*,struct stat*);
  static const auto real_stat=reinterpret_cast<Stat>(::dlsym(RTLD_NEXT,"lstat"));
  assert(real_stat);
  const int result=real_stat(path,info);
  if (result==0) same_tick(info);
  return result;
}
#endif

#if defined(__linux__)
extern "C" int inotify_add_watch(int fd,const char* path,std::uint32_t mask) noexcept {
  using Watch=int (*)(int,const char*,std::uint32_t);
  static const auto watch=reinterpret_cast<Watch>(::dlsym(RTLD_NEXT,"inotify_add_watch"));
  assert(watch);
  const int prior=errno;
  struct stat info{};
  if (storage_child && ::stat(path,&info)==0 &&
      ::unlink(fault_marker(::getpid(),info,"watch").data())==0) {
    errno=ENOSPC;
    return -1;
  }
  errno=prior;
  return watch(fd,path,mask);
}
#endif

extern "C" ssize_t pread(int fd,void* bytes,std::size_t count,off_t offset) {
  using Read=ssize_t (*)(int,void*,std::size_t,off_t);
  static const auto read_at=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"pread");
    Read result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  assert(read_at);
  const int prior=errno;
  struct stat info{};
  if (storage_child && count && offset>=0 && ::fstat(fd,&info)==0 &&
      info.st_size>0 && offset<info.st_size) {
    const auto remaining=static_cast<std::uint64_t>(info.st_size-offset);
    if (offset==232 && count==32 && info.st_size==264 &&
        ::unlink(fault_marker(::getpid(),info,"receipt-read").data())==0) {
      errno=EIO;
      return -1;
    }
    // Only a non-final lane can consume this fault on a one-frame prefix
    // or two-frame seal. A serial fallback reads the entire fixture.
    if (!offset && count<remaining &&
        ::unlink(fault_marker(::getpid(),info,"first-lane").data())==0) {
      errno=EIO;
      return -1;
    }
    if (count>=remaining) {
      // Single-request probes in the storage child. A stamp-only change
      // leaves every byte intact, and the next cold opener must still see
      // the veto. Read the witness twice after the first cut / active read:
      // the second one opens the final manifest check before replying.
      static thread_local int retouch=-1;
      static thread_local unsigned witness_reads{};
      static thread_local bool after_wal{};
      const auto worker=::getpid();
      // Only the old cut read AFTER the entire synced WAL has been read
      // may consume these markers. A bad returned byte leaves every stamp
      // unchanged. The disk variant damages the file itself.
      static thread_local bool read_synced_wal{};
      if (fd==synced_wal) read_synced_wal=true;
      static thread_local int old_cut=-1;
      if (read_synced_wal && ::unlink(fault_marker(worker,info,"cut-select").data())==0)
        old_cut=fd;
      if (old_cut>=0 && ::unlink(fault_marker(worker,info,"overwrite").data())==0) {
        // An equal-length overwrite during re-selection must be caught before
        // any append, including when both file timestamps are unchanged.
        struct stat cut{};
        std::uint8_t byte{};
        assert(::fstat(old_cut,&cut)==0 && cut.st_size>0);
        assert(read_at(old_cut,&byte,1,cut.st_size-1)==1);
        byte^=1;
        assert(::pwrite(old_cut,&byte,1,cut.st_size-1)==1);
#if defined(GTRADER_TEST_CUT_TIMESTAMPS)
        hidden_write=cut;
#endif
      }
      if (old_cut>=0 && ::unlink(fault_marker(worker,info,"selection").data())==0) {
        errno=EIO;
        return -1;
      }
      if (read_synced_wal && ::unlink(fault_marker(worker,info,"cut-byte").data())==0) {
        const auto n=read_at(fd,bytes,count,offset);
        assert(n>0 && static_cast<std::uint64_t>(n)==remaining);
        static_cast<std::uint8_t*>(bytes)[n-1]^=1;
        return n;
      }
      if (read_synced_wal && ::unlink(fault_marker(worker,info,"cut-disk").data())==0) {
        std::uint8_t last{};
        assert(read_at(fd,&last,1,info.st_size-1)==1);
        last^=1;
        assert(::pwrite(fd,&last,1,info.st_size-1)==1);
      }
      if (read_synced_wal && ::unlink(fault_marker(worker,info,"wal-stamp").data())==0) {
        const struct timespec stamps[2]{{0,UTIME_OMIT},{1,0}};
        assert(::futimens(synced_wal,stamps)==0);
      }
      if (::unlink(fault_marker(worker,info,"retouch").data())==0 ||
          (synced_witness>=0 && ::unlink(fault_marker(worker,info,"post-retouch").data())==0))
        retouch=fd;
      const auto closing=fault_marker(worker,info,"closing");
      if (retouch>=0 && (fd==synced_witness || ::access(closing.data(),F_OK)==0) &&
          ++witness_reads==2) {
        const struct timespec stamps[2]{{0,UTIME_OMIT},{1,0}};
        assert(::futimens(retouch,stamps)==0 &&
               (fd==synced_witness || ::unlink(closing.data())==0));
        retouch=-1;
      }
      if (::unlink(fault_marker(worker,info,"wal-read").data())==0) after_wal=true;
      const auto marker=fault_marker(worker,info,fd==synced_cut ? "after-cut-sync" :
          after_wal ? "after-wal" :
          synced_witness>=0 ? "late-pread" : "pread");
      if (remaining==1 && synced_witness>=0 && ::access(marker.data(),F_OK)==0) {
        // The worker resets counters at request entry. Before consuming the
        // marker require prepare, commit and a fresh read-back, in that order.
        // This ends sampling only on the terminal injected failure.
        const auto counts=ems::gro2_read_metrics_v1();
        assert(counts.quorum_transactions==3 && counts.quorum_ns>0);
      }
      if (remaining==1 && fd==synced_cut && ::access(marker.data(),F_OK)==0) {
        const auto counts=ems::gro2_read_metrics_v1();
        assert(counts.quorum_transactions==1 && !counts.witness_syncs);
      }
      if (remaining==1 && ::unlink(marker.data())==0) {
        errno=EIO;
        return -1;
      }
      // Force the exact-read loop to reach the final byte separately.
      if (remaining>1 && ::access(marker.data(),F_OK)==0)
        count=static_cast<std::size_t>(remaining-1);
    }
  }
  errno=prior;
  return read_at(fd,bytes,count,offset);
}

extern "C" int fsync(int fd) {
  using Sync=int (*)(int);
  static const auto sync_file=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  assert(sync_file);
  const int prior=errno;
  struct stat info{};
  if (storage_child && ::fstat(fd,&info)==0 &&
      ::unlink(fault_marker(::getpid(),info,"fsync").data())==0) {
    errno=EIO;
    return -1;
  }
  errno=prior;
  const int result=sync_file(fd);
  const int saved=errno;
  if (storage_child && result==0 && info.st_size==264 && ::lseek(fd,0,SEEK_CUR)==264) {
    if (::unlink(fault_marker(::getpid(),info,"receipt-synced").data())==0) ::_exit(84);
    if (::unlink(fault_marker(::getpid(),info,"receipt-error").data())==0) {
      errno=EIO;
      return -1;
    }
  }
#if defined(__linux__) || defined(__APPLE__)
  // The old writer has been destroyed. The successor has just created
  // its own WAL and has not yet been bound to the witness.
  static int prior_segment=-1;
  const auto rewrite=[](int old) {
    std::uint8_t byte{};
    assert(old>=0 && ::read(old,&byte,1)==1 && ::pwrite(old,&byte,1,0)==1 && ::close(old)==0);
  };
  if (storage_child && result==0 && S_ISDIR(info.st_mode) &&
      ::faccessat(fd,ems::gro2_continuation_path_v1("routes.gro2",2).c_str(),F_OK,0)==0) {
    const auto open_prior=[&] {
      return ::openat(fd,ems::gro2_continuation_path_v1("routes.gro2",0).c_str(),
                      O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    };
    if (::unlink(fault_marker(::getpid(),info,"handoff").data())==0) rewrite(open_prior());
    if (::unlink(fault_marker(::getpid(),info,"hold-prior").data())==0) {
      prior_segment=open_prior();
      assert(prior_segment>=0);
    }
  }
  if (storage_child && result==0 && prior_segment>=0 &&
      ::unlink(fault_marker(::getpid(),info,"manifest-synced").data())==0) {
    rewrite(prior_segment);
    prior_segment=-1;
  }
#endif
  if (storage_child && result==0 &&
      ::unlink(fault_marker(::getpid(),info,"arm-wal").data())==0) synced_wal=fd;
  if (storage_child && result==0 &&
      ::unlink(fault_marker(::getpid(),info,"arm-cut").data())==0) synced_cut=fd;
  if (storage_child && result==0 &&
      ::unlink(fault_marker(::getpid(),info,"arm").data())==0) {
    synced_witness=fd;
  }
  if (storage_child && result==0 &&
      ::unlink(fault_marker(::getpid(),info,"drop-reply").data())==0)
    ::_exit(83);
  errno=saved;
  return result;
}

namespace {
constexpr auto frame_size=ems::Gro2FrameV1{}.size();

ems::Gro2RecordV1 plan(std::uint64_t id) {
  ems::Gro2RecordV1 record;
  for (std::size_t i=0;i<46;++i) record.fields[i]=i+1;
  record.fields[0]=id;
  record.fields[10]=100+id;
  record.fields[11]=1;
  record.fields[26]=0;
  if (id>1) {
    record.version=2;
    record.fields[46]=37;
  }
  return record;
}

struct Fixture {
  ems::Gro2WriterRetirementV1 retirement;
  ems::Gro2ContinuationManifestReceiptV1 receipt;
  fs::path active(std::size_t generation) const {
    return ems::gro2_continuation_path_v1(retirement.snapshot.source_path,generation);
  }
};

Fixture publish(const fs::path& root,ems::Gro2QuorumConfigV1 config={},bool tip=false) {
  assert(fs::create_directory(root));
  const auto source=root/"packed"/"routes.gro2";
  const auto manifest=source.parent_path()/"manifest.g2m";
  const auto witness=root/"independent.g2h";
  const auto frame=ems::encode_gro2(plan(1));
  std::array<std::uint8_t,32> digest{};
  assert(frame && gtrader::runtime::plugin_sha256_bytes_v1(*frame,digest));
  const auto retirement=ems::publish_gro2_packed_genesis_v1(source,*frame,digest,2,witness,config);
  assert(retirement);
  const auto initial=[&] {
    ems::Gro2WalV1 active(*retirement,ems::Gro2WalOpenModeV1::CreateNew);
    const auto create=tip ? ems::publish_gro2_witnessed_tip_v1 :
                            ems::publish_gro2_continuation_cut_store_v1;
    return create(
        ems::gro2_manifest_cut_path_v1(manifest,0),active);
  }();
  assert(initial);
  const auto receipt=ems::publish_gro2_continuation_manifest_v1(
      manifest,*retirement,*initial,witness);
  assert(receipt && receipt->witness);
  return {*retirement,*receipt};
}

void reject_competitors(const Fixture& f) {
  {
    ems::Gro2ContinuationManifestV1 direct(f.receipt,f.retirement);
    assert(!direct.latest());
  }
  Store other(f.retirement,f.receipt);
  assert(!other.healthy() && !other.retained());
}

void verify_rotation(const Fixture& f) {
  std::optional<Store> store;
  store.emplace(f.retirement,f.receipt);
  assert(store->healthy() && store->retained() && store->generation()==0);
  const auto worker=store->process_id();
  assert(worker>0 && worker!=::getpid());
  reject_competitors(f);

  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ems::Gro2RecordV1 observed;
    const bool rejected=!store->healthy() && !store->retained() &&
        store->read_plan(1,observed)==Plan::Unavailable &&
        store->append_unknown_if_ready(plan(1))!=Unknown::Appended;
    store.reset(); // Must not signal, reap or shut down the parent's helper.
    ::_exit(rejected ? 0 : 2);
  }
  int result{};
  assert(::waitpid(child,&result,0)==child && WIFEXITED(result) && !WEXITSTATUS(result));
  assert(store->healthy() && store->process_id()==worker && !fs::file_size(f.active(0)));

  ems::Gro2RecordV1 observed;
  assert(store->read_plan(1,observed)==Plan::Ready && observed.fields==plan(1).fields);
  assert(store->read_plan(2,observed)==Plan::Missing && !store->unknown(2).has_value());
  assert(store->has_ready_version(1)==true && store->has_ready_version(2)==false);
  assert(store->append_unknown_if_ready(plan(1))==Unknown::Appended);
  for (std::size_t generation=0;generation<2;++generation) {
    const auto next=plan(generation+2);
    assert(store->append_ready(next)==Ready::Appended);
    const bool guarded=f.receipt.quorum_genesis!=0;
    bool scoped=!guarded;
    assert(store->read_plan_with_location(generation+2,observed,scoped)==Plan::Ready &&
           scoped==guarded && store->completion_link_current()==guarded);
    assert(store->append_ready(next)==Ready::Replay);
    assert(store->append_unknown_if_ready(next)==Unknown::SegmentFull);
    ems::reset_gro2_read_metrics_v1();
    assert(store->rotate() && store->generation()==generation+1);
    const auto rotation=ems::gro2_read_metrics_v1();
    std::uint64_t elapsed{};
    for (const auto ns:rotation.rotation_ns) {
      assert(ns>0 && ns<=rotation.process_service_ns-elapsed);
      elapsed+=ns;
    }
    assert(rotation.process_requests==1 && rotation.manifest_commits==1);
    assert(store->healthy() && store->retained() && store->process_id()==worker);
    // Both the original token and one transferred across a live rotation
    // must block a new plan. Only the plan lookup may report a negative.
    ems::reset_gro2_read_metrics_v1();
    for (const auto id:{1ULL,2ULL}) {
      auto reused=plan(10);
      reused.fields[10]=plan(id).fields[10];
      assert(store->append_ready(reused)==Ready::Conflict);
    }
    const auto conflicts=ems::gro2_read_metrics_v1();
    for (const auto ns:conflicts.rotation_ns) assert(ns==0);
    assert(conflicts.plan_misses==2 && !conflicts.token_misses &&
           !conflicts.historical_ready_reads && !conflicts.active_ready_reads);
    const auto saved=store->ready(next.fields[0]);
    assert(saved && saved->fields==next.fields && saved->version==next.version &&
           store->has_ready_version(next.version)==true &&
           store->unknown(next.fields[0])==false);
    if (!generation) assert(store->append_unknown_if_ready(next)==Unknown::Appended);
  }
  assert(fs::file_size(f.active(2))==0);
  const auto first=store->capture_unknown(1);
  const auto second=store->capture_unknown(2);
  assert(first && first->path==f.retirement.snapshot.source_path &&
         first->device==f.retirement.snapshot.archive.source.device &&
         first->inode==f.retirement.snapshot.archive.source.inode &&
         first->ready_offset==0 && first->unknown_offset==frame_size &&
         first->ready.fields==plan(1).fields && first->unknown.fields[0]==1);
  assert(second && second->ready_offset==2*frame_size &&
         second->unknown_offset==3*frame_size && second->ready.fields==plan(2).fields);
}

void reject_unknown(Store& store) {
  const auto result=store.append_unknown_if_ready(plan(3));
  assert(result==Unknown::Unavailable || result==Unknown::IoError);
}

void verify_faults(const Fixture& f) {
  const auto replica=f.retirement.snapshot.archive.path/"0.gro2";
  const auto oldest=f.active(0);
  auto seal=oldest;
  seal+=".g2r";
  const auto& witness=f.receipt.witness->path;
  const auto active=f.active(2);
  const auto cut=ems::gro2_manifest_cut_path_v1(f.receipt.path,2);
  const auto empty_size=fs::file_size(cut);
  const auto unchanged=[&] {
    assert(fs::file_size(active)==0 && fs::file_size(cut)==empty_size);
  };
  {
    // The full Ready must cross the process boundary, not just the plan ID.
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.unknown(3)==false);
    auto stale=plan(3);
    ++stale.fields[46];
    assert(store.append_unknown_if_ready(stale)==Unknown::Unavailable);
    unchanged();
  }
  for (const auto& target:{oldest,seal,replica}) {
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.generation()==2);
    struct stat original{};
    assert(::stat(target.c_str(),&original)==0 && original.st_size>1);
    assert(::chmod(target.c_str(),0600)==0);
    const int fd=::open(target.c_str(),O_RDWR|O_CLOEXEC);
    assert(fd>=0 && ::fchmod(fd,original.st_mode&0777)==0);
    const auto offset=original.st_size-1;
    std::uint8_t saved{};
    assert(::pread(fd,&saved,1,offset)==1);
    const auto changed=static_cast<std::uint8_t>(saved^1U);
    assert(::pwrite(fd,&changed,1,offset)==1 && ::fsync(fd)==0);
    reject_unknown(store);
    assert(!store.healthy() && !store.capture_unknown(1));
    unchanged();
    assert(::pwrite(fd,&saved,1,offset)==1 && ::fsync(fd)==0 && ::close(fd)==0);
  }
  {
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.retained());
    const auto saved=witness.parent_path()/"saved.g2h";
    fs::rename(witness,saved);
    assert(fs::copy_file(saved,witness));
    reject_unknown(store);
    assert(!store.retained() && !store.healthy());
    unchanged();
    fs::rename(saved,witness);
  }
  for (const auto& target:{f.retirement.snapshot.source_path,replica,oldest,seal,witness}) {
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.unknown(3)==false);
    {
      Fault fault(store.process_id(),target,"pread");
      reject_unknown(store);
    }
    unchanged();
  }
}

void verify_worker_death(const Fixture& f) {
  {
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.unknown(3)==false);
    assert(store.append_unknown_if_ready(plan(3))==Unknown::Appended);
    assert(store.unknown(3)==true);
    if (f.receipt.quorum_genesis)
      assert(store.completion_link_current() && store.publication_current());
    // Lose the storage worker between durable Unknown and the final
    // publication check. Leave sole responsibility for reaping to Client.
    const auto worker=store.process_id();
    assert(worker>0 && worker!=::getpid() && ::kill(worker,SIGKILL)==0);
    siginfo_t status{};
    int rc{};
    do {
      rc=::waitid(P_PID,static_cast<id_t>(worker),&status,WEXITED|WNOWAIT);
    } while (rc<0 && errno==EINTR);
    assert(rc==0 && status.si_pid==worker && status.si_code==CLD_KILLED &&
           status.si_status==SIGKILL);
    assert(!store.completion_link_current());
    if (f.receipt.quorum_genesis) assert(!store.publication_current());
    reject_competitors(f);
    ems::Gro2RecordV1 observed;
    assert(store.read_plan(3,observed)==Plan::Unavailable &&
           !store.healthy() && !store.retained() && !store.capture_unknown(3));
    reject_unknown(store);
    reject_competitors(f);
  }
  Store recovered(f.retirement,f.receipt);
  assert(recovered.healthy() && recovered.generation()==2);
  assert(recovered.append_unknown_if_ready(plan(3))==Unknown::AlreadyUnknown);
  const auto proof=recovered.capture_unknown(3);
  assert(proof && proof->ready_offset==4*frame_size &&
         proof->unknown_offset==5*frame_size && proof->ready.fields==plan(3).fields &&
         fs::file_size(f.active(2))==frame_size);
}

void verify_lost_reply(const Fixture& f) {
  {
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.unknown(1)==false);
    {
      // Kill the child at the successful witness fsync before replying.
      Fault fault(store.process_id(),f.receipt.witness->path,"drop-reply");
      assert(store.append_unknown_if_ready(plan(1))==Unknown::IoError);
    }
    assert(!store.healthy() && !store.retained());
    reject_competitors(f);
    assert(store.append_unknown_if_ready(plan(1))!=Unknown::Appended);
  }
  Store recovered(f.retirement,f.receipt);
  assert(recovered.healthy() && recovered.unknown(1)==true);
  assert(recovered.append_unknown_if_ready(plan(1))==Unknown::AlreadyUnknown);
  assert(fs::file_size(f.active(0))==frame_size);
}

void verify_occupied_cut(const Fixture& f) {
  const auto cut=ems::gro2_manifest_cut_path_v1(f.receipt.path,1);
  {
    Store store(f.retirement,f.receipt);
    assert(store.healthy());
    assert(store.append_unknown_if_ready(plan(1))==Unknown::Appended);
    assert(store.append_ready(plan(2))==Ready::Appended);
    const int fd=::open(cut.c_str(),O_CREAT|O_EXCL|O_WRONLY|O_CLOEXEC,0600);
    assert(fd>=0 && ::close(fd)==0);
    assert(!store.rotate() && !store.healthy());
    auto seal=f.active(0);
    seal+=".g2r";
    assert(!fs::exists(seal) && fs::remove(cut));
  }
  Store recovered(f.retirement,f.receipt);
  assert(recovered.healthy() && recovered.generation()==0);
  assert(recovered.rotate() && recovered.generation()==1);
  assert(recovered.unknown(1)==true && recovered.unknown(2)==false);
}

void verify_uncertain_sync(const Fixture& f) {
  const auto active=f.active(0);
  const auto before=fs::file_size(f.receipt.initial.path);
  {
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.unknown(1)==false);
    {
      Fault fault(store.process_id(),active,"fsync");
      assert(store.append_unknown_if_ready(plan(1))==Unknown::IoError);
    }
    assert(!store.healthy() && !store.retained() && !store.capture_unknown(1));
    assert(store.append_unknown_if_ready(plan(1))!=Unknown::Appended);
    assert(store.append_ready(plan(2))!=Ready::Appended);
    assert(fs::file_size(active)==frame_size && fs::file_size(f.receipt.initial.path)==before);
  }
  // A full frame ahead of both durable cuts must not be adopted on restart.
  Store blocked(f.retirement,f.receipt);
  assert(!blocked.healthy() && !blocked.retained() && !blocked.capture_unknown(1));
}

// Independent namespaces, identical commands. Neither writer has a Gateway.
void verify_tiered_history(const fs::path& root,std::uint64_t port,std::uint64_t cluster) {
  const auto fresh=[&](const char* name,std::uint64_t window) {
    ems::Gro2QuorumConfigV1 config{cluster,port,{}};
    config.archive_window_ms=window;
    assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
    return publish(root/name,config);
  };
  // The closing check must retain custody through the reply, including
  // the manifest read after the last full post-commit WAL and cut reads.
  for (const bool claim:{false,true}) {
    for (const bool cut:{false,true}) {
      for (const bool stamp:{false,true}) {
        const auto name=std::string(claim ? "unknown-" : "ready-")+
            (cut ? "cut-" : "wal-")+(stamp ? "post-stamp" : "post-read");
        const auto f=fresh(name.c_str(),5000);
        {
          Store store(f.retirement,f.receipt);
          assert(store.healthy());
          if (claim) assert(store.append_ready(plan(2))==Ready::Appended);
          Fault fault(store.process_id(),cut ? f.receipt.initial.path : f.active(0),
                      stamp ? "post-retouch" : "late-pread",f.receipt.witness->path);
          if (claim) assert(store.append_unknown_if_ready(plan(2))==Unknown::IoError);
          else assert(store.append_ready(plan(2))==Ready::IoError);
          assert(fault.consumed() && !store.healthy() && !store.retained());
        }
        assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
      }
    }
  }
  // The synced WAL has advanced, but the old cut must still match through
  // the last byte, with WAL custody intact, before writing anything to it.
  for (const bool claim:{false,true}) {
    for (const std::string_view phase:{"cut-byte","cut-disk","wal-stamp","manifest","witness",
                                       "during-selection"}) {
      const auto name=std::string(claim ? "unknown-old-" : "ready-old-")+std::string(phase);
      const auto f=fresh(name.c_str(),5000);
      const auto& cut=f.receipt.initial.path;
      const auto contents=[](const fs::path& file) {
        std::ifstream input(file,std::ios::binary);
        assert(input);
        return std::string(std::istreambuf_iterator<char>(input),{});
      };
      {
        Store store(f.retirement,f.receipt);
        assert(store.healthy() && store.append_ready(plan(2))==Ready::Appended);
        const auto old=contents(cut);
        const auto witness=contents(f.receipt.witness->path);
        assert(!old.empty() && !witness.empty());
        const bool overwrite=phase=="during-selection";
        const bool select=phase=="manifest" || phase=="witness" || overwrite;
        Fault fault(store.process_id(),cut,select ? "cut-select" : phase.data(),f.active(0),"arm-wal");
        if (select)
          fault.on_selection(store.process_id(),phase=="manifest" ?
                             f.receipt.path : f.receipt.witness->path,overwrite);
        if (claim) assert(store.append_unknown_if_ready(plan(2))==Unknown::IoError);
        else assert(store.append_ready(plan(3))==Ready::IoError);
        assert(fault.consumed() && !store.healthy() && !store.retained());
        assert(fs::file_size(f.active(0))==2*frame_size &&
               contents(f.receipt.witness->path)==witness);
        auto expected=old;
        if (phase=="cut-disk" || overwrite) expected.back()^=1;
        assert(contents(cut)==expected);
        if (expected!=old) {
          const int fd=::open(cut.c_str(),O_WRONLY|O_CLOEXEC);
          assert(fd>=0 && ::pwrite(fd,&old.back(),1,old.size()-1)==1 &&
                 ::fsync(fd)==0 && ::close(fd)==0 && contents(cut)==old);
        }
      }
      Store cold(f.retirement,f.receipt);
      assert(!cold.healthy() && !cold.retained());
      assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
    }
  }
  // A synced cut is still provisional until its entire content is read back.
  // Both Ready and Unknown must leave the old witness untouched on failure.
  for (const bool claim:{false,true}) {
    const auto f=fresh(claim ? "claim-cut-sync" : "ready-cut-sync",5000);
    const auto& cut=f.receipt.initial.path;
    const auto witness=[&] {
      std::ifstream file(f.receipt.witness->path,std::ios::binary);
      assert(file);
      return std::string(std::istreambuf_iterator<char>(file),{});
    };
    {
      Store store(f.retirement,f.receipt);
      assert(store.healthy());
      if (claim) assert(store.append_ready(plan(2))==Ready::Appended);
      const auto original=witness();
      const auto before=fs::file_size(cut);
      assert(!original.empty());
      Fault fault(store.process_id(),cut,"after-cut-sync",cut,"arm-cut");
      if (claim) assert(store.append_unknown_if_ready(plan(2))==Unknown::IoError);
      else assert(store.append_ready(plan(2))==Ready::IoError);
      assert(fault.consumed() && !store.healthy() && !store.retained());
      assert(fs::file_size(cut)>before && witness()==original);
    }
    {
      Store cold(f.retirement,f.receipt);
      assert(!cold.healthy() && !cold.retained());
    }
    assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
  }
  // Both appends must retain three WAL observations and all quorum phases.
  // Compare active G2W5 with the full policy and an archived dependency.
  for (const bool tiered:{false,true}) {
    const auto f=fresh(tiered ? "active-appends" : "full-appends",tiered ? 5000 : 0);
    Store store(f.retirement,f.receipt);
    assert(store.healthy());
    for (const bool claim:{false,true}) {
      const auto& cut=f.receipt.initial.path;
      const auto before=fs::file_size(cut);
      ems::reset_gro2_read_metrics_v1();
      ems::reset_gro2_write_metrics_v1();
      if (claim) assert(store.append_unknown_if_ready(plan(2))==Unknown::Appended);
      else assert(store.append_ready(plan(2))==Ready::Appended);
      const auto reads=ems::gro2_read_metrics_v1();
      const auto writes=ems::gro2_write_metrics_v1();
      const auto after=fs::file_size(cut);
      assert(after>before && reads.process_requests==1 && reads.quorum_transactions==3 &&
             reads.witness_syncs==1 && writes.durable_syncs==1 &&
             writes.bytes_written==frame_size && !writes.measurement_errors);
      using Phase=ems::detail::Gro2QuorumPhaseV1;
      for (const auto phase:{Phase::Prepare,Phase::Commit,Phase::Observe})
        assert(reads.quorum_phases[static_cast<std::size_t>(phase)].calls==1);
      if (tiered) assert(reads.tiered_checks==3 && !reads.archive_compare_bytes &&
                         reads.witness_checks==16);
      else assert(!reads.tiered_checks && reads.archive_compare_bytes);
      // Only the built-in active append may share the adjacent reads.
      // Keep a complete post-sync read before witness advance and two more
      // around the final WAL comparison, after the remote read-back.
      assert(reads.cut_store_bytes_returned==(tiered ? 5 : 7)*before+(tiered ? 3 : 5)*after);
      auto observed=plan(99);
      bool active=!claim;
      assert(store.read_plan(2,observed,active)==(claim ? Plan::Unknown : Plan::Ready));
      assert(active==claim && observed.fields==plan(2).fields);
    }
  }
  for (const bool claim:{false,true}) {
    for (const bool after:{false,true}) {
      const auto f=fresh(claim ? (after ? "claim-after" : "claim-before") :
                                (after ? "ready-after" : "ready-before"),5000);
      const auto& cut=f.receipt.initial.path;
      {
        Store store(f.retirement,f.receipt);
        assert(store.healthy() && store.append_ready(plan(2))==Ready::Appended);
        const auto original=fs::file_size(cut);
        // Force a short read and last-byte EIO on either side of the
        // existing active frame. Neither failure can advance the writer.
        Fault fault(store.process_id(),cut,after ? "after-wal" : "pread",
                    after ? f.active(0) : fs::path{},"wal-read");
        if (claim) assert(store.append_unknown_if_ready(plan(2))==Unknown::IoError);
        else assert(store.append_ready(plan(3))==Ready::IoError);
        assert(fault.consumed() && !store.healthy() && !store.retained() &&
               fs::file_size(f.active(0))==frame_size && fs::file_size(cut)==original);
      }
      assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
    }
  }
  // Exercise Healthy, an active hit and a missing lookup. None may
  // escape with stale custody, including an unchanged inode and size.
  for (const std::string_view phase:{"cut-stamp","wal-stamp","cut-start","cut-end"}) {
    for (unsigned request=0;request<3;++request) {
      const auto f=fresh((std::string(phase)+std::to_string(request)).c_str(),5000);
      {
        Store store(f.retirement,f.receipt);
        assert(store.healthy() && store.append_ready(plan(2))==Ready::Appended);
        const auto active=f.active(0);
        const auto& cut=f.receipt.initial.path;
        const auto stamp=phase=="cut-stamp" || phase=="wal-stamp";
        Fault fault(store.process_id(),phase=="wal-stamp" ? active : cut,
            stamp ? "retouch" : phase=="cut-end" ? "after-wal" : "pread",
            stamp ? f.receipt.witness->path : phase=="cut-end" ? active : fs::path{},
            stamp ? "closing" : "wal-read");
        auto output=plan(99);
        if (!request) assert(!store.healthy());
        else assert(store.read_plan(request==1 ? 2 : 3,output)==Plan::Unavailable &&
                    output.fields==plan(99).fields);
        assert(fault.consumed() && !store.retained() && !store.healthy());
      }
      assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
    }
  }
  const auto full=fresh("full",0);
  const auto tiered=fresh("tiered",5000);
  assert(full.retirement.snapshot.quorum.nonce!=tiered.retirement.snapshot.quorum.nonce);
  for (const auto* f:{&full,&tiered}) {
    auto changed=f->retirement;
    changed.snapshot.quorum.archive_window_ms=f==&full ? 5000 : 0;
    Store wrong(changed,f->receipt);
    assert(!wrong.healthy() && !wrong.retained());
  }
  {
    auto local=tiered.retirement;
    auto receipt=tiered.receipt;
    local.snapshot.quorum={};
    receipt.quorum_genesis=0;
    Store downgraded(local,receipt);
    assert(!downgraded.healthy() && !downgraded.retained());
  }
  for (const bool restart:{false,true}) {
    Store baseline(full.retirement,full.receipt),candidate(tiered.retirement,tiered.receipt);
    const auto both=[&](auto operation,auto expected) {
      assert(operation(baseline)==expected);
      assert(operation(candidate)==expected);
    };
    const auto check_active=[&](const ems::Gro2ReadMetricsV1& reads) {
      const auto generation=candidate.generation();
      const auto cut=ems::gro2_manifest_cut_path_v1(tiered.receipt.path,generation);
      const auto active=fs::file_size(tiered.active(generation));
      // A full cut read on each side of the entire active WAL. Independent
      // witness checks still surround both manifest selection and reply.
      assert(reads.process_requests==1 && reads.quorum_transactions==1 &&
             reads.tiered_checks==1 && !reads.archive_compare_bytes &&
             reads.cut_store_bytes_returned==2*fs::file_size(cut) &&
             reads.bytes_returned>=active+reads.cut_store_bytes_returned &&
             reads.witness_checks==6);
    };
    const auto lookup=[&](std::uint64_t id,Plan expected,bool archived) {
      for (auto* store:{&baseline,&candidate}) {
        auto observed=plan(99);
        ems::reset_gro2_read_metrics_v1();
        bool active=true;
        assert(store->read_plan(id,observed,active)==expected);
        assert(active==(!archived && expected==Plan::Unknown));
        const auto reads=ems::gro2_read_metrics_v1();
        assert(reads.process_requests==1 && reads.quorum_transactions>0);
        assert((reads.archive_compare_bytes>0)==(store==&baseline || archived));
        if (store==&candidate && !archived) {
          check_active(reads);
        }
        if (store==&baseline) assert(!reads.tiered_checks);
        assert(store->completion_link_current());
        const auto wanted=plan(expected==Plan::Missing ? 99 : id);
        const auto matches=[&](const auto& value) {
          return value.kind==wanted.kind && value.version==wanted.version &&
                 value.fields==wanted.fields;
        };
        assert(matches(observed));
        auto located=plan(99);
        bool scoped=true;
        assert(store->read_plan_with_location(id,located,scoped)==expected && matches(located));
        assert(scoped==(!archived && expected!=Plan::Missing));
      }
    };
    if (!restart) {
      lookup(2,Plan::Missing,false);
      lookup(1,Plan::Ready,true);
      const auto& cut=tiered.receipt.initial.path;
      const auto prior=fs::file_size(cut);
      assert(baseline.append_unknown_if_ready(plan(1))==Unknown::Appended);
      ems::reset_gro2_read_metrics_v1();
      assert(candidate.append_unknown_if_ready(plan(1))==Unknown::Appended);
      const auto archived=ems::gro2_read_metrics_v1();
      assert(!archived.tiered_checks && archived.archive_compare_bytes &&
             archived.cut_store_bytes_returned==7*prior+5*fs::file_size(cut));
      lookup(1,Plan::Unknown,true); // Ready sealed, Unknown in this active segment.
      both([](Store& s){ return s.append_ready(plan(2)); },Ready::Appended);
      lookup(2,Plan::Ready,false);
      both([](Store& s){ return s.append_ready(plan(2)); },Ready::Replay);
      auto conflict=plan(2);
      ++conflict.fields[46];
      both([&](Store& s){ return s.append_ready(conflict); },Ready::Conflict);
      both([](Store& s){ return s.append_unknown_if_ready(plan(2)); },Unknown::SegmentFull);
      both([](Store& s){ return s.rotate(); },true);
      lookup(2,Plan::Ready,true);
      both([](Store& s){ return s.append_unknown_if_ready(plan(2)); },Unknown::Appended);
    }
    both([](Store& s){ return s.generation(); },std::size_t{1});
    ems::reset_gro2_read_metrics_v1();
    assert(candidate.healthy());
    check_active(ems::gro2_read_metrics_v1());
    lookup(3,Plan::Missing,false);
    for (const auto id:{1ULL,2ULL}) {
      lookup(id,Plan::Unknown,true);
      auto reused=plan(3);
      reused.fields[10]=plan(id).fields[10];
      both([&](Store& s){ return s.append_ready(reused); },Ready::Conflict);
      both([&](Store& s){ return s.append_ready(plan(id)); },Ready::AlreadyUnknown);
      both([&](Store& s){ return s.append_unknown_if_ready(plan(id)); },Unknown::AlreadyUnknown);
      const auto ready=plan(id);
      ems::Gro2RecordV1 unknown;
      unknown.kind=ems::Gro2KindV1::Unknown;
      unknown.version=ready.version;
      unknown.fields[0]=id;
      for (auto* store:{&baseline,&candidate}) {
        const auto proof=store->capture_unknown(id);
        assert(proof && proof->ready_offset==(2*id-2)*frame_size &&
               proof->unknown_offset==(2*id-1)*frame_size &&
               proof->ready.kind==ready.kind && proof->ready.version==ready.version &&
               proof->ready.fields==ready.fields && proof->unknown.kind==unknown.kind &&
               proof->unknown.version==unknown.version && proof->unknown.fields==unknown.fields);
      }
    }
    assert(fs::file_size(full.active(1))==frame_size && fs::file_size(tiered.active(1))==frame_size);
  }

  // A one-shot EIO on a cold replica must be discovered without any request.
  // Once the worker latches the veto, even a clean reopen must stay offline.
  using Manifest=ems::Gro2ContinuationManifestV1;
  assert(Manifest::audit_quorum_v1(tiered.receipt,tiered.retirement));
  {
    Store store(tiered.retirement,tiered.receipt);
    // Acquire the shared fence before the last reply. Lock contention can
    // outlast a previous reply's audit window, even with a healthy worker.
    // An idle fault must disconnect first, then wait for this fence.
    const gtrader::runtime::RetirementPublicationFenceV1 publication;
    assert(store.healthy() && store.generation()==1 && store.publication_current());
    Fault fault(store.process_id(),tiered.retirement.snapshot.archive.path/"0.gro2","pread");
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(8);
    while (!fault.consumed() && std::chrono::steady_clock::now()<end)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    while (store.publication_current() && std::chrono::steady_clock::now()<end)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    // Check before healthy() can discard the socket on a failed RPC.
    assert(!store.completion_link_current());
    assert(fault.consumed() && !store.publication_current() && !store.healthy() &&
           !store.retained());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    siginfo_t child{};
    assert(::waitid(P_PID,static_cast<id_t>(store.process_id()),&child,
                    WEXITED|WNOWAIT|WNOHANG)==0 && !child.si_pid);
  }
  {
    Store cold(tiered.retirement,tiered.receipt);
    assert(!cold.healthy() && !cold.retained() && !cold.capture_unknown(2));
  }
  assert(!Manifest::audit_quorum_v1(tiered.receipt,tiered.retirement));
  assert(Manifest::audit_quorum_v1(full.receipt,full.retirement));

  // Loss of the worker while waiting for the handoff fence must not let
  // a transient EIO disappear on the next open.
  const auto interrupted=fresh("idle-fault-before-veto",5000);
  {
    Store store(interrupted.retirement,interrupted.receipt);
    const gtrader::runtime::RetirementPublicationFenceV1 publication;
    // Start with a live reply so expiry cannot end the wait before injection.
    assert(store.healthy() && store.publication_current());
    Fault fault(store.process_id(),interrupted.retirement.snapshot.archive.path/"0.gro2","pread");
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(4);
    while (store.publication_current() && std::chrono::steady_clock::now()<end)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(fault.consumed() && !store.publication_current());
    assert(::kill(store.process_id(),SIGKILL)==0);
  }
  assert(!Manifest::audit_quorum_v1(interrupted.receipt,interrupted.retirement));
  {
    Store cold(interrupted.retirement,interrupted.receipt);
    assert(!cold.healthy());
  }

#if defined(__linux__)
  const auto exhausted=fresh("watch-failed",0);
  {
    Store store(exhausted.retirement,exhausted.receipt);
    assert(store.healthy());
    Fault fault(store.process_id(),exhausted.retirement.snapshot.archive.path/"0.gro2","watch");
    assert(!store.healthy() && fault.consumed() && !store.retained());
  }
  assert(!Manifest::audit_quorum_v1(exhausted.receipt,exhausted.retirement));
  // Immutable history stays under observation between requests, even with
  // per-request full reads. Same-byte writes do not change the digest.
  for (auto window:{0u,5000u})
      for (std::string_view phase:{"retained","rotate","cut-error","handoff"}) {
    if (window && phase=="handoff") continue;
    const auto name="rewrite-"+std::string(phase)+"-"+std::to_string(window);
    const auto rewritten=fresh(name.c_str(),window);
    {
      Store store(rewritten.retirement,rewritten.receipt);
      assert(store.healthy() && store.retained());
      assert(store.append_unknown_if_ready(plan(1))==Unknown::Appended);
      assert(store.append_ready(plan(2))==Ready::Appended && store.rotate());
      if (phase=="rotate" || phase=="handoff") {
        assert(store.append_unknown_if_ready(plan(2))==Unknown::Appended);
        assert(store.append_ready(plan(3))==Ready::Appended);
      }
      assert(store.healthy() && store.retained());
      if (phase=="handoff") {
        Fault fault(store.process_id(),rewritten.active(0).parent_path(),"handoff");
        assert(!store.rotate() && fault.consumed());
      } else {
        const int fd=::open(rewritten.active(0).c_str(),O_RDWR|O_CLOEXEC);
        std::uint8_t byte{};
        assert(fd>=0 && ::pread(fd,&byte,1,0)==1 &&
               ::pwrite(fd,&byte,1,0)==1 && ::close(fd)==0);
        std::optional<Fault> fault;
        if (phase=="cut-error")
          fault.emplace(store.process_id(),ems::gro2_manifest_cut_path_v1(rewritten.receipt.path,1),
                        "pread");
        assert(!(phase=="rotate" ? store.rotate() : store.retained()));
      }
      assert(!store.healthy());
    }
    assert(!Manifest::audit_quorum_v1(rewritten.receipt,rewritten.retirement));
  }
#endif

  // A stopped worker cannot renew a lease by running a late audit.
  const auto overdue=fresh("expired",5000);
  {
    Store store(overdue.retirement,overdue.receipt);
    assert(store.healthy());
    const auto worker=store.process_id();
    assert(worker>0 && ::kill(worker,SIGSTOP)==0);
    int status{};
    assert(::waitpid(worker,&status,WUNTRACED)==worker && WIFSTOPPED(status));
    std::this_thread::sleep_for(std::chrono::milliseconds(5100));
    // No RPC or renewal has run while the child is stopped.
    assert(!store.completion_link_current());
    assert(::kill(worker,SIGCONT)==0);
    assert(store.append_ready(plan(2))==Ready::IoError && !store.healthy());
    assert(!fs::file_size(overdue.active(0)));
  }
  assert(!Manifest::audit_quorum_v1(overdue.receipt,overdue.retirement));

  // Neither a previously verified snapshot nor a fast negative lookup may
  // hide a visible change to a sealed file, even before the next patrol.
  const auto changed=fresh("changed",5000);
  verify_rotation(changed);
  {
    Store store(changed.retirement,changed.receipt);
    assert(store.healthy());
    const auto sealed=changed.active(0);
    const int fd=::open(sealed.c_str(),O_RDWR|O_CLOEXEC);
    std::uint8_t byte{};
    assert(fd>=0 && ::pread(fd,&byte,1,0)==1);
    const auto flipped=static_cast<std::uint8_t>(byte^1U);
    assert(::pwrite(fd,&flipped,1,0)==1 && ::fsync(fd)==0);
    assert(store.append_ready(plan(4))==Ready::IoError && !store.healthy());
    assert(!fs::file_size(changed.active(2)));
    assert(::pwrite(fd,&byte,1,0)==1 && ::fsync(fd)==0 && ::close(fd)==0);
  }
  assert(!Manifest::audit_quorum_v1(changed.receipt,changed.retirement));

  // Active byte faults after the witness sync must never wait for a patrol.
  for (bool claim:{false,true}) {
    const auto f=fresh(claim ? "active-unknown" : "active-ready",5000);
    {
      Store store(f.retirement,f.receipt);
      assert(store.healthy());
      if (claim) assert(store.append_ready(plan(2))==Ready::Appended);
      Fault fault(store.process_id(),f.active(0),"late-pread",f.receipt.witness->path);
      if (claim) assert(store.append_unknown_if_ready(plan(2))==Unknown::IoError);
      else assert(store.append_ready(plan(2))==Ready::IoError);
      assert(!store.healthy());
    }
    assert(!Manifest::audit_quorum_v1(f.receipt,f.retirement));
  }
}

void verify_quorum_tip(const fs::path& root,std::uint64_t port,std::uint64_t cluster) {
  using Manifest=ems::Gro2ContinuationManifestV1;
  ems::Gro2QuorumConfigV1 config{cluster,port,{}};
  assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
  const auto f=publish(root/"tip",config,true);
  auto legacy=f.receipt;
  legacy.initial.witnessed_tip=false;
  assert(!Manifest::audit_quorum_v1(legacy,f.retirement));
  verify_rotation(f);
  const auto tip=ems::gro2_manifest_cut_path_v1(f.receipt.path,2);
  for (unsigned i=0;i<=2;++i)
    assert(fs::file_size(ems::gro2_manifest_cut_path_v1(f.receipt.path,i))==120);
  const auto witness=f.receipt.witness->path;
  assert(fs::copy_file(tip,root/"old-tip") && fs::copy_file(witness,root/"old-head"));
  {
    Store store(f.retirement,f.receipt);
    assert(store.healthy() && store.append_unknown_if_ready(plan(3))==Unknown::Appended);
  }
  assert(fs::file_size(tip)==120 && Manifest::audit_quorum_v1(f.receipt,f.retirement));
  {
    Store cold(f.retirement,f.receipt);
    assert(cold.healthy() && cold.unknown(3)==true);
  }
  // Restore a coherent older generation-2 frontier in place. The manifest,
  // sealed history and all file identities remain unchanged.
  fs::resize_file(f.active(2),0);
  for (const auto& path:{tip,witness}) {
    struct stat before{},after{};
    assert(::stat(path.c_str(),&before)==0);
    const auto old=root/(path==tip ? "old-tip" : "old-head");
    const int fd=::open(path.c_str(),O_WRONLY|O_NOFOLLOW);
    const int src=::open(old.c_str(),O_RDONLY|O_NOFOLLOW);
    std::array<char,232> bytes{};
    assert(fd>=0 && src>=0 && before.st_size==(path==tip ? 120 : 232) &&
           ::read(src,bytes.data(),bytes.size())==before.st_size &&
           ::write(fd,bytes.data(),before.st_size)==before.st_size &&
           ::fsync(fd)==0 && ::close(src)==0 && ::close(fd)==0 &&
           ::stat(path.c_str(),&after)==0 && after.st_ino==before.st_ino);
  }
  assert(!Manifest::audit_quorum_v1(f.receipt,f.retirement));
  Store blocked(f.retirement,f.receipt);
  assert(!blocked.healthy() && !blocked.retained());
}

void verify_quorum_readers(const fs::path& root,std::uint64_t port,std::uint64_t cluster) {
  for (const std::string_view test:{"source","copy","sealed"}) {
    ems::Gro2QuorumConfigV1 config{cluster,port,{}};
    assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
    const auto f=publish(root/("readers-"+std::string(test)),config,true);
    {
      Store worker(f.retirement,f.receipt,true);
      assert(worker.healthy() && worker.append_unknown_if_ready(plan(1))==Unknown::Appended &&
             worker.append_ready(plan(2))==Ready::Appended && worker.rotate());
      auto target=f.active(0);
      if (test=="source") target=f.retirement.snapshot.source_path;
      if (test=="copy") target=f.retirement.snapshot.archive.path/"0.gro2";
      Fault fault(worker.process_id(),target,"first-lane");
      assert(!worker.healthy() && fault.consumed() && !worker.retained());
    }
    // Changing execution policy on restart cannot escape the fault.
    Store serial(f.retirement,f.receipt);
    assert(!serial.healthy() && !ems::Gro2ContinuationManifestV1::audit_quorum_v1(
        f.receipt,f.retirement));
  }
}

void verify_reserved_worker(const fs::path& root,std::uint64_t port,std::uint64_t cluster) {
  using Manifest=ems::Gro2ContinuationManifestV1;
  for (const std::string_view phase:{"drop-reply","receipt-synced","receipt-error","receipt-read",
                                    "old-proof","old-local","late-pread","clean"}) {
    ems::Gro2QuorumConfigV1 config{cluster,port,{}};
    config.reserved_append=true;
    assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
    const auto f=publish(root/("reserved-"+std::string(phase)),config,true);
    const auto witness=f.receipt.witness->path;
    assert(fs::file_size(witness)==264);
    {
      auto wrong=f.retirement;
      wrong.snapshot.quorum.reserved_append=false;
      assert(!Manifest::audit_quorum_v1(f.receipt,wrong));
      Store unsupported(f.retirement,f.receipt,false);
      assert(!unsupported.healthy());
    }
    {
      Store writer(f.retirement,f.receipt,true);
      assert(writer.healthy() && writer.append_unknown_if_ready(plan(1))==Unknown::Appended &&
             writer.append_ready(plan(2))==Ready::Appended && writer.rotate() &&
             writer.generation()==1 && writer.append_unknown_if_ready(plan(2))==Unknown::Appended);
    }
    const auto cut=ems::gro2_manifest_cut_path_v1(f.receipt.path,1);
    const auto old=f.receipt.path.parent_path();
    assert(fs::copy_file(witness,old/"saved-head") && fs::copy_file(cut,old/"saved-cut"));
    {
      Store writer(f.retirement,f.receipt,true);
      assert(writer.healthy() && writer.unknown(2)==true);
      if (phase=="old-proof" || phase=="old-local" || phase=="clean") {
        assert(writer.append_ready(plan(3))==Ready::Appended);
      } else {
        const bool late=phase=="late-pread";
        Fault fault(writer.process_id(),late ? f.active(0) : witness,phase.data(),
                    late ? witness : fs::path{});
        assert(writer.append_ready(plan(3))==Ready::IoError && !writer.healthy());
      }
    }
    if (phase=="old-local" || phase=="old-proof") {
      const auto restore=[](const fs::path& src,const fs::path& dst,off_t offset) {
        const int from=::open(src.c_str(),O_RDONLY|O_NOFOLLOW);
        const int to=::open(dst.c_str(),O_RDWR|O_NOFOLLOW);
        struct stat info{};
        assert(from>=0 && to>=0 && ::fstat(from,&info)==0 && info.st_size>offset);
        std::array<char,264> data{};
        const auto n=info.st_size-offset;
        assert(n<=264 && ::pread(from,data.data(),n,offset)==n &&
               ::pwrite(to,data.data(),n,offset)==n && ::fsync(to)==0 &&
               ::close(to)==0 && ::close(from)==0);
      };
      if (phase=="old-local") {
        fs::resize_file(f.active(1),frame_size);
        restore(old/"saved-cut",cut,0);
      }
      restore(old/"saved-head",witness,phase=="old-local" ? 0 : 232);
    }
    const bool complete=phase=="receipt-synced" || phase=="clean";
    assert(Manifest::audit_quorum_v1(f.receipt,f.retirement).has_value()==complete);
    Store cold(f.retirement,f.receipt,true);
    assert(cold.healthy()==complete);
    if (complete) {
      assert(cold.unknown(3)==false && cold.rotate() && cold.generation()==2 &&
             cold.append_unknown_if_ready(plan(3))==Unknown::Appended && cold.healthy());
    } else assert(!cold.retained());
  }
}

void verify_idle_notice(const fs::path& root,std::uint64_t port,std::uint64_t cluster) {
  for (const std::string_view which:{"source","copy","oldest","latest","marker","interrupted",
                                     "handoff","manifest-synced"}) {
    ems::Gro2QuorumConfigV1 config{cluster,port,{}};
    config.reserved_append=true;
    assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
    const auto f=publish(root/("idle-notice-"+std::string(which)),config,true);
    {
      Store writer(f.retirement,f.receipt,true);
      assert(writer.healthy() && writer.append_unknown_if_ready(plan(1))==Unknown::Appended);
      assert(writer.append_ready(plan(2))==Ready::Appended && writer.rotate());
      assert(writer.append_unknown_if_ready(plan(2))==Unknown::Appended);
      assert(writer.append_ready(plan(3))==Ready::Appended);
      if (which=="handoff" || which=="manifest-synced") {
        const auto contents=[](const fs::path& file) {
          std::ifstream input(file,std::ios::binary);
          assert(input);
          return std::string(std::istreambuf_iterator<char>(input),{});
        };
        const auto before=contents(f.receipt.path);
        const auto witness=contents(f.receipt.witness->path);
        const auto dir=f.active(0).parent_path();
        if (which=="handoff") {
          Fault fault(writer.process_id(),dir,"handoff");
          assert(!writer.rotate() && fault.consumed());
          assert(contents(f.receipt.path)==before);
        } else {
          Fault fault(writer.process_id(),f.receipt.path,"manifest-synced",dir,"hold-prior");
          assert(!writer.rotate() && fault.consumed());
          assert(contents(f.receipt.path).size()>before.size());
        }
        assert(contents(f.receipt.witness->path)==witness);
      } else {
        assert(writer.rotate() && writer.append_unknown_if_ready(plan(3))==Unknown::Appended);
        auto path=f.active(0);
        if (which=="source") path=f.retirement.snapshot.source_path;
        if (which=="copy") path=f.retirement.snapshot.archive.path/"0.gro2";
        if (which=="latest") path=f.active(1);
        if (which=="marker") path+=".g2r";
        std::optional<gtrader::runtime::RetirementPublicationFenceV1> publication;
        if (which=="interrupted") publication.emplace();
        assert(writer.healthy() && writer.publication_current());
        // No RPC after this write. A byte comparison on restart alone cannot
        // distinguish the event from an untouched, healthy history.
        if (which=="source" || which=="copy" || which=="marker") {
          const struct timespec stamp[2]{{0,UTIME_OMIT},{1,0}};
          assert(::utimensat(AT_FDCWD,path.c_str(),stamp,AT_SYMLINK_NOFOLLOW)==0);
        } else {
          const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC|O_NOFOLLOW);
          std::uint8_t byte{};
          assert(fd>=0 && ::pread(fd,&byte,1,0)==1 && ::pwrite(fd,&byte,1,0)==1 &&
                 ::fsync(fd)==0 && ::close(fd)==0);
        }
        const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(4);
        while (writer.publication_current() && std::chrono::steady_clock::now()<end)
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(!writer.publication_current() && !writer.completion_link_current());
        if (publication) assert(::kill(writer.process_id(),SIGKILL)==0);
      }
    }
    assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
    Store cold(f.retirement,f.receipt,true);
    assert(!cold.healthy() && !cold.retained());
  }
}

void verify_quorum_errors(const fs::path& root,std::uint64_t port,std::uint64_t cluster) {
  verify_idle_notice(root,port,cluster);
  verify_reserved_worker(root,port,cluster);
  verify_quorum_readers(root,port,cluster);
  verify_quorum_tip(root,port,cluster);
  verify_tiered_history(root,port,cluster);
  {
    ems::Gro2QuorumConfigV1 config{cluster,port,{}};
    assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
    const auto f=publish(root/"quorum-worker-death",config);
    verify_rotation(f);
    verify_worker_death(f);
  }
  for (const bool tip:{false,true})
  for (const std::string_view test:{"source","copy","oldest","seal","prepared",
                                    "late-ready","late-unknown"}) {
    ems::Gro2QuorumConfigV1 config{cluster,port,{}};
    assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
    const auto f=publish(root/((tip ? "tip-" : "")+std::string(test)),config,tip);
    verify_rotation(f);
    const bool late=test=="late-ready" || test=="late-unknown";
    {
      Store store(f.retirement,f.receipt);
      assert(store.healthy() && store.unknown(3)==false);
      auto target=f.active(0);
      if (test=="source") target=f.retirement.snapshot.source_path;
      if (test=="copy") target=f.retirement.snapshot.archive.path/"0.gro2";
      if (test=="seal") target+=".g2r";
      if (test=="prepared") target=f.receipt.witness->path;
      // Crash between local sync and quorum commit, or force EIO on the
      // final byte of an old object while the local image stays intact.
      // The first old-segment read after witness sync must still happen
      // before success. Its EIO must veto the committed namespace on reopen.
      Fault fault(store.process_id(),target,
                  late ? "late-pread" : test=="prepared" ? "drop-reply" : "pread",
                  late ? f.receipt.witness->path : fs::path{});
      if (test=="late-ready") assert(store.append_ready(plan(4))==Ready::IoError);
      else reject_unknown(store);
      assert(!store.healthy() && !store.retained());
    }
    assert(fs::file_size(f.active(2))==((late || test=="prepared") ? frame_size : 0U));
    // Fault injection has ended. A fresh worker and an audit must both
    // reject the latched veto or orphan intent even with readable bytes.
    Store cold(f.retirement,f.receipt);
    assert(!cold.healthy() && !cold.retained());
    assert(!ems::Gro2ContinuationManifestV1::audit_quorum_v1(f.receipt,f.retirement));
  }
}
} // namespace

int main(int argc,char** argv) {
  if (argc==2 && std::string_view(argv[1])=="--gro2-storage-child-v1") {
    storage_child=true;
    return gtrader::ems::run_gro2_storage_child_v1();
  }
  gtrader::ems::enable_gro2_storage_host_v1();
  std::array<std::uint8_t,32> digest{};
  if (!gtrader::runtime::plugin_sha256_bytes_v1(ems::Gro2FrameV1{},digest)) return 77;
  char path[]="/tmp/gro2-process-store-XXXXXX";
  assert(::mkdtemp(path));
  const fs::path root=path;
  if (argc==4 && std::string_view(argv[1])=="--quorum-faults") {
    const auto number=[](std::string_view text) {
      std::uint64_t value{};
      const auto last=text.data()+text.size();
      const auto parsed=std::from_chars(text.data(),last,value);
      assert(parsed.ec==std::errc{} && parsed.ptr==last && value);
      return value;
    };
    verify_quorum_errors(root,number(argv[2]),number(argv[3]));
    fs::remove_all(root);
    return 0;
  }
  assert(argc==1);
  const auto fixture=publish(root/"rotations");
  {
    // A local process cannot select quorum-only G2M2. Dropping the
    // caller's requirement would admit this otherwise valid G2M1 fixture.
    auto wrong=fixture.receipt;
    wrong.initial.witnessed_tip=true;
    Store refused(fixture.retirement,wrong);
    assert(!refused.healthy() && !refused.retained());
  }
  {
    Store unsupported(fixture.retirement,fixture.receipt,true);
    assert(!unsupported.healthy() && !unsupported.retained());
  }
  verify_rotation(fixture);
  verify_faults(fixture);
  verify_worker_death(fixture);
  verify_lost_reply(publish(root/"lost-reply"));
  verify_occupied_cut(publish(root/"occupied"));
  verify_uncertain_sync(publish(root/"uncertain"));
  fs::remove_all(root);
}

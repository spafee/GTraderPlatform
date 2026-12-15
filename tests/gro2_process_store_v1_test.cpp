#include <gtrader/ems/gro2_process_store_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <array>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <sys/random.h>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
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
bool witness_synced{};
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
        const fs::path& after_sync={}) {
    struct stat info{};
    assert(worker>0 && worker!=::getpid() && ::stat(target.c_str(),&info)==0);
    marker_=fault_marker(worker,info,operation).data();
    assert(::mkdir(marker_.parent_path().c_str(),0700)==0);
    const int fd=::open(marker_.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    assert(fd>=0 && ::close(fd)==0);
    if (!after_sync.empty()) {
      assert(::stat(after_sync.c_str(),&info)==0);
      const int arm=::open(fault_marker(worker,info,"arm").data(),
                           O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
      assert(arm>=0 && ::close(arm)==0);
    }
  }
  ~Fault() {
    // Neither the test driver nor a different inode can satisfy this check.
    assert(!fs::exists(marker_) && fs::remove(marker_.parent_path()));
  }
};
} // namespace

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
    if (count>=remaining) {
      const auto marker=fault_marker(::getpid(),info,witness_synced ? "late-pread" : "pread");
      if (remaining==1 && witness_synced && ::access(marker.data(),F_OK)==0) {
        // The worker resets counters at request entry. Before consuming the
        // marker require prepare, commit and a fresh read-back, in that order.
        // This ends sampling only on the terminal injected failure.
        const auto counts=ems::gro2_read_metrics_v1();
        assert(counts.quorum_transactions==3 && counts.quorum_ns>0);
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
  if (storage_child && result==0 &&
      ::unlink(fault_marker(::getpid(),info,"arm").data())==0)
    witness_synced=true;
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

Fixture publish(const fs::path& root,ems::Gro2QuorumConfigV1 config={}) {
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
    return ems::publish_gro2_continuation_cut_store_v1(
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
    assert(store->append_ready(next)==Ready::Replay);
    assert(store->append_unknown_if_ready(next)==Unknown::SegmentFull);
    assert(store->rotate() && store->generation()==generation+1);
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
void verify_quorum_errors(const fs::path& root,std::uint64_t port,std::uint64_t cluster) {
  for (const std::string_view test:{"source","copy","oldest","seal","prepared",
                                    "late-ready","late-unknown"}) {
    ems::Gro2QuorumConfigV1 config{cluster,port,{}};
    assert(::getentropy(config.nonce.data(),config.nonce.size())==0);
    const auto f=publish(root/test,config);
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
  verify_rotation(fixture);
  verify_faults(fixture);
  verify_worker_death(fixture);
  verify_lost_reply(publish(root/"lost-reply"));
  verify_occupied_cut(publish(root/"occupied"));
  verify_uncertain_sync(publish(root/"uncertain"));
  fs::remove_all(root);
}

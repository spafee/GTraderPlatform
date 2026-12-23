#include <gtrader/ems/gro2_sealed_store_v1.hpp>
#include <gtrader/ems/gro2_wal_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>

#include <algorithm>
#include <atomic>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>
#include <poll.h>
#if defined(__linux__)
#include <sys/inotify.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace gtrader::ems;

namespace {
// Only armed around one offline seal. Index zero means no injected error.
struct SealSyncProbe {
  std::size_t fail_at{},calls{};
  std::array<std::uint64_t,4> elapsed_ns{};
  std::array<struct stat,4> files{};
};
thread_local SealSyncProbe* seal_sync{};
thread_local bool reject_next_allocation{};
thread_local std::size_t* largest_cold_allocation{};
thread_local std::size_t allocations_before_rejection{};
struct ArchiveReadProbe {
  dev_t device{};
  ino_t inode{};
  std::size_t bytes{};
  std::size_t calls{};
  std::size_t max_read{};
  bool interrupt_next{};
  std::size_t interrupts{};
  std::optional<std::uint64_t> error_offset{};
  // When armed, require sequential whole-source passes. Zero observes only.
  std::optional<std::size_t> source_fault_pass{};
  std::size_t largest_request{};
  std::optional<std::uint64_t> corrupt_offset{};
  const void* largest_buffer{};
  std::size_t corrupt_after_bytes{};
};
thread_local std::optional<ArchiveReadProbe> archive_reads;
// All reader lanes must see this one-shot fault. The handoff joins them
// before the test releases the borrowed stat record.
std::atomic<const struct stat*> initial_lease_fault{};
struct ActiveReadFault {
  struct stat file;
  off_t offset;
  bool mismatch{};
};
std::atomic<const ActiveReadFault*> active_fault{};
struct HistoryMutationProbe {
  dev_t device;
  ino_t inode;
  std::size_t remaining_marker_reads;
  int target;
  std::uint8_t byte;
  off_t offset{16};
};
thread_local std::optional<HistoryMutationProbe> change_history;
#if defined(__linux__)
thread_local bool fail_watch{};
#endif
#if defined(__linux__) && defined(__GLIBC__)
#if __GLIBC_PREREQ(2,33)
// Older glibc headers may use an inline __lxstat instead.
#define GTRADER_TEST_SAME_TICK_LSTAT
thread_local const struct stat* same_tick{};
thread_local bool same_tick_observed{};
#endif
#endif
}

#if defined(GTRADER_TEST_SAME_TICK_LSTAT)
extern "C" int lstat(const char* path,struct stat* info) noexcept {
  using Stat=int (*)(const char*,struct stat*);
  static const auto real_lstat=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"lstat");
    Stat result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  assert(real_lstat);
  const int result=real_lstat(path,info);
  if (result==0 && same_tick && change_history && !change_history->remaining_marker_reads &&
      info->st_dev==same_tick->st_dev && info->st_ino==same_tick->st_ino) {
    info->st_mtim=same_tick->st_mtim;
    info->st_ctim=same_tick->st_ctim;
    same_tick_observed=true;
  }
  return result;
}
#endif

#if defined(__linux__)
extern "C" int inotify_add_watch(int fd,const char* path,std::uint32_t mask) noexcept {
  if (std::exchange(fail_watch,false)) {
    errno=ENOSPC;
    return -1;
  }
  using Watch=int (*)(int,const char*,std::uint32_t);
  static const auto add=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"inotify_add_watch");
    Watch result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  assert(add);
  return add(fd,path,mask);
}
#endif

extern "C" int fsync(int descriptor) {
  using Sync=int (*)(int);
  static const auto sync_file=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  assert(sync_file);
  if (!seal_sync) return sync_file(descriptor);
  auto& probe=*seal_sync;
  const auto index=probe.calls++;
  assert(index<probe.files.size());
  assert(::fstat(descriptor,&probe.files[index])==0);
  if (probe.calls==probe.fail_at) {
    errno=EIO;
    return -1;
  }
  using Clock=std::chrono::steady_clock;
  const auto start=Clock::now();
  const int result=sync_file(descriptor);
  const int error=errno;
  probe.elapsed_ns[index]=std::chrono::duration_cast<std::chrono::nanoseconds>(
      Clock::now()-start).count();
  errno=error;
  return result;
}

extern "C" ssize_t pread(int descriptor,void* buffer,std::size_t size,off_t offset) {
  using Read=ssize_t (*)(int,void*,std::size_t,off_t);
  static const Read read=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"pread");
    Read result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  if (!read) {
    errno=ENOSYS;
    return -1;
  }
  struct stat file{};
  const auto* lease=initial_lease_fault.load();
  const auto* active=active_fault.load();
  const bool identified=(lease || active || archive_reads || change_history) && ::fstat(descriptor,&file)==0;
  if (active && identified && active->file.st_dev==file.st_dev &&
      active->file.st_ino==file.st_ino && offset>=0 && offset<=active->offset &&
      static_cast<std::uint64_t>(active->offset-offset)<size) {
    if (active->mismatch) {
      const auto n=read(descriptor,buffer,size,offset);
      assert(n>active->offset-offset && active_fault.exchange(nullptr)==active);
      static_cast<std::uint8_t*>(buffer)[active->offset-offset]^=1;
      return n;
    }
    if (offset==active->offset) {
      assert(active_fault.exchange(nullptr)==active);
      errno=EIO;
      return -1;
    }
    size=static_cast<std::size_t>(active->offset-offset);
  }
  if (lease && identified && file.st_dev==lease->st_dev && file.st_ino==lease->st_ino &&
      offset==0 && initial_lease_fault.exchange(nullptr)) {
    assert(size>0 && size<static_cast<std::size_t>(file.st_size));
    errno=EIO;
    return -1;
  }
  auto* const probe=identified && archive_reads && file.st_dev==archive_reads->device &&
      file.st_ino==archive_reads->inode ? &*archive_reads : nullptr;
  if (probe && size>=probe->largest_request) {
    probe->largest_request=size;
    probe->largest_buffer=buffer;
  }
  if (probe && probe->interrupt_next) {
    probe->interrupt_next=false;
    ++probe->interrupts;
    errno=EINTR;
    return -1;
  }
  if (probe && probe->max_read && size>probe->max_read) size=probe->max_read;
  if (probe && probe->error_offset) {
    const auto at=static_cast<std::uint64_t>(offset);
    if (at>=*probe->error_offset) {
      errno=EIO;
      return -1;
    }
    size=static_cast<std::size_t>(std::min<std::uint64_t>(size,*probe->error_offset-at));
  }
  const auto result=read(descriptor,buffer,size,offset);
  if (result>0 && probe) {
    if (probe->source_fault_pass) {
      assert(file.st_size>0 && offset>=0);
      const auto length=static_cast<std::size_t>(file.st_size);
      assert(static_cast<std::size_t>(offset)==probe->bytes%length);
      if (offset+result==file.st_size && probe->bytes/length+1==*probe->source_fault_pass)
        static_cast<std::uint8_t*>(buffer)[result-1]^=1;
    }
    probe->bytes+=static_cast<std::size_t>(result);
    ++probe->calls;
    const auto at=static_cast<std::uint64_t>(offset);
    if (probe->corrupt_offset && probe->bytes>probe->corrupt_after_bytes &&
        *probe->corrupt_offset>=at &&
        *probe->corrupt_offset-at<static_cast<std::uint64_t>(result))
      static_cast<std::uint8_t*>(buffer)[*probe->corrupt_offset-at]^=1;
  }
  if (result>0 && identified && change_history && file.st_dev==change_history->device &&
      file.st_ino==change_history->inode && change_history->remaining_marker_reads &&
      --change_history->remaining_marker_reads==0)
    assert(::pwrite(change_history->target,&change_history->byte,1,change_history->offset)==1);
  return result;
}

void* operator new(std::size_t bytes) {
  if (largest_cold_allocation)
    *largest_cold_allocation=std::max(*largest_cold_allocation,bytes);
  if (reject_next_allocation) {
    if (allocations_before_rejection==0) {
      reject_next_allocation=false;
      throw std::bad_alloc();
    }
    --allocations_before_rejection;
  }
  if (auto* memory=std::malloc(bytes ? bytes : 1)) return memory;
  throw std::bad_alloc();
}

[[gnu::noinline]] void operator delete(void* memory) noexcept { std::free(memory); }
[[gnu::noinline]] void operator delete(void* memory,std::size_t) noexcept { ::operator delete(memory); }

namespace {
void verify_prefix_checkpoint(const std::filesystem::path& directory,
                              const Gro2RecordV1& ready) {
  const auto source=directory/"prefix.gro2";
  const auto checkpoint=directory/"prefix.g2p";
  std::optional<Gro2PrefixCheckpointV1> receipt;
  bool fail_sync=false;
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::CreateNew,[&](int fd) {
      return fail_sync ? -1 : ::fsync(fd);
    });
    assert(!publish_gro2_prefix_checkpoint_v1(checkpoint,wal));
    assert(!std::filesystem::exists(checkpoint));
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const std::array<std::uint8_t,1> probe{1};
    std::array<std::uint8_t,32> digest;
    if (!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest)) {
      assert(!publish_gro2_prefix_checkpoint_v1(checkpoint,wal));
      assert(!std::filesystem::exists(checkpoint));
      return;
    }
    fail_sync=true;
    assert(!publish_gro2_prefix_checkpoint_v1(checkpoint,wal));
    assert(!std::filesystem::exists(checkpoint));
    fail_sync=false;
    assert(!publish_gro2_prefix_checkpoint_v1(source,wal));
    receipt=publish_gro2_prefix_checkpoint_v1(checkpoint,wal);
    assert(receipt && receipt->cut.byte_cut==Gro2FrameV1{}.size());
    assert(std::filesystem::file_size(checkpoint)==64);
    assert(std::filesystem::file_size(source)==Gro2FrameV1{}.size());
    assert(!publish_gro2_prefix_checkpoint_v1(checkpoint,wal));
    assert(verify_gro2_prefix_checkpoint_v1(*receipt,wal));
    {
      gtrader::runtime::HotPathIoScopeV1 guard;
      const auto denied=directory/"owner-guard.g2p";
      assert(!publish_gro2_prefix_checkpoint_v1(denied,wal));
      assert(!verify_gro2_prefix_checkpoint_v1(*receipt,wal));
      assert(!std::filesystem::exists(denied));
    }
    auto invalid=*receipt;
    ++invalid.cut.byte_cut;
    assert(!verify_gro2_prefix_checkpoint_v1(invalid,wal));
    invalid=*receipt;
    invalid.cut.sha256[0]^=1;
    assert(!verify_gro2_prefix_checkpoint_v1(invalid,wal));
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    assert(verify_gro2_prefix_checkpoint_v1(*receipt,wal));

    // A cut proves its prefix only. The current WAL must also remain healthy.
    std::fstream file(source,std::ios::binary|std::ios::in|std::ios::out);
    const auto suffix_offset=static_cast<std::streamoff>(receipt->cut.byte_cut)+8;
    file.seekg(suffix_offset);
    char saved{};
    file.get(saved);
    assert(file);
    file.seekp(suffix_offset);
    file.put(static_cast<char>(saved^1));
    file.flush();
    assert(file && !verify_gro2_prefix_checkpoint_v1(*receipt,wal));
    file.seekp(suffix_offset);
    file.put(saved);
    file.flush();
    assert(file && verify_gro2_prefix_checkpoint_v1(*receipt,wal));
  }
  {
    const auto incomplete=directory/"incomplete.g2p";
    // Fail the sidecar write after writing part of its image. The child opens
    // its own WAL, with no inherited live writer.
    const pid_t child=::fork();
    assert(child>=0);
    if (child==0) {
      const struct rlimit limit{20,20};
      if (::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
          ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(2);
      Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
      if (!wal.healthy() || !verify_gro2_prefix_checkpoint_v1(*receipt,wal))
        ::_exit(3);
      ::_exit(publish_gro2_prefix_checkpoint_v1(incomplete,wal) ? 4 : 0);
    }
    int status{};
    assert(::waitpid(child,&status,0)==child);
    assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
    assert(std::filesystem::file_size(incomplete)<64);
  }
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    assert(verify_gro2_prefix_checkpoint_v1(*receipt,wal));
    auto unrelated=*receipt;
    unrelated.path=directory/"incomplete.g2p";
    assert(!verify_gro2_prefix_checkpoint_v1(unrelated,wal));
    {
      std::fstream file(checkpoint,std::ios::binary|std::ios::in|std::ios::out);
      file.seekp(4);
      file.put(1);
      file.flush();
      assert(file && !verify_gro2_prefix_checkpoint_v1(*receipt,wal));
      file.seekp(4);
      file.put(0);
      file.flush();
      assert(file && verify_gro2_prefix_checkpoint_v1(*receipt,wal));
    }
    std::filesystem::resize_file(checkpoint,63);
    assert(!verify_gro2_prefix_checkpoint_v1(*receipt,wal));
  }
  // Use a new receipt after the deliberate truncation.
  const auto replacement_checkpoint=directory/"replaced.g2p";
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    receipt=publish_gro2_prefix_checkpoint_v1(replacement_checkpoint,wal);
    assert(receipt && verify_gro2_prefix_checkpoint_v1(*receipt,wal));
  }
  const auto old_checkpoint=directory/"old-checkpoint.g2p";
  std::filesystem::rename(replacement_checkpoint,old_checkpoint);
  std::filesystem::copy_file(old_checkpoint,replacement_checkpoint);
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    assert(!verify_gro2_prefix_checkpoint_v1(*receipt,wal));
  }
  std::filesystem::rename(old_checkpoint,replacement_checkpoint);
  auto rewritten=ready;
  ++rewritten.fields[12];
  const auto frame=encode_gro2(rewritten);
  assert(frame);
  {
    std::fstream file(source,std::ios::binary|std::ios::in|std::ios::out);
    file.write(reinterpret_cast<const char*>(frame->data()),frame->size());
    file.flush();
    assert(file);
  }
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    assert(wal.healthy() && wal.ready(ready.fields[0])->fields==rewritten.fields);
    assert(!verify_gro2_prefix_checkpoint_v1(*receipt,wal));
    receipt=publish_gro2_prefix_checkpoint_v1(directory/"rewritten.g2p",wal);
    assert(receipt && verify_gro2_prefix_checkpoint_v1(*receipt,wal));
  }
  const auto moved_source=directory/"moved-during-sync.gro2";
  const auto rejected=directory/"rejected.g2p";
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting,[&](int fd) {
      std::filesystem::rename(source,moved_source);
      std::filesystem::copy_file(moved_source,source);
      return ::fsync(fd);
    });
    assert(wal.healthy());
    assert(!publish_gro2_prefix_checkpoint_v1(rejected,wal));
    assert(!std::filesystem::exists(rejected));
  }
  std::filesystem::rename(moved_source,source);
  const auto old_source=directory/"old-source.gro2";
  std::filesystem::rename(source,old_source);
  std::filesystem::copy_file(old_source,source);
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    assert(wal.healthy());
    assert(!verify_gro2_prefix_checkpoint_v1(*receipt,wal));
  }
}
void verify_segment_archive(const std::filesystem::path& directory,
                            const Gro2RecordV1& ready) {
  const auto source=directory/"archive-source.gro2";
  const auto checkpoint=directory/"archive-source.g2p";
  const auto archive_path=directory/"sealed";
  std::optional<Gro2PrefixCheckpointV1> cut;
  std::optional<Gro2SegmentArchiveV1> archive;
  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  constexpr std::size_t sealed_frames=9;
  constexpr std::size_t segment_frames=4;
  {
    Gro2WalV1 wal(source);
    auto record=ready;
    for (std::size_t i=0;i<(sealed_frames-1)/2;++i) {
      assert(wal.append_ready(record)==Gro2ReadyStatusV1::Appended);
      assert(wal.append_unknown(record.fields[0])==Gro2UnknownStatusV1::Appended);
      ++record.fields[0];
      ++record.fields[10];
    }
    assert(wal.append_ready(record)==Gro2ReadyStatusV1::Appended);
    cut=publish_gro2_prefix_checkpoint_v1(checkpoint,wal);
    if (!cut) {
      std::array<std::uint8_t,32> digest;
      const std::array<std::uint8_t,1> probe{1};
      assert(!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest));
      Gro2PrefixCheckpointV1 unavailable;
      unavailable.path=checkpoint;
      unavailable.cut.byte_cut=sealed_frames*frame_bytes;
      assert(!publish_gro2_segment_archive_v1(
          archive_path,segment_frames,unavailable,wal));
      assert(!std::filesystem::exists(archive_path));
      return;
    }
    assert(wal.append_unknown(record.fields[0])==Gro2UnknownStatusV1::Appended);
    assert(!publish_gro2_segment_archive_v1(archive_path,0,*cut,wal));
    assert(!publish_gro2_segment_archive_v1(archive_path,16385,*cut,wal));
    auto forged=*cut;
    forged.cut.sha256[0]^=1;
    assert(!publish_gro2_segment_archive_v1(archive_path,segment_frames,forged,wal));
    {
      gtrader::runtime::HotPathIoScopeV1 guard;
      assert(!publish_gro2_segment_archive_v1(archive_path,segment_frames,*cut,wal));
    }
    assert(!std::filesystem::exists(archive_path));
    archive=publish_gro2_segment_archive_v1(archive_path,segment_frames,*cut,wal);
    assert(archive && archive->segments.size()==3);
    assert(std::filesystem::file_size(archive_path/"0.gro2")==segment_frames*frame_bytes);
    assert(std::filesystem::file_size(archive_path/"1.gro2")==segment_frames*frame_bytes);
    assert(std::filesystem::file_size(archive_path/"2.gro2")==frame_bytes);
    assert(std::filesystem::file_size(archive_path/"catalog.g2a")==80+3*48);
    std::ifstream retained(source,std::ios::binary);
    std::string source_prefix(sealed_frames*frame_bytes,'\0');
    retained.read(source_prefix.data(),static_cast<std::streamsize>(source_prefix.size()));
    assert(retained);
    std::string copied_prefix;
    for (const auto* name:{"0.gro2","1.gro2","2.gro2"}) {
      std::ifstream file(archive_path/name,std::ios::binary);
      assert(file);
      copied_prefix.append(std::istreambuf_iterator<char>(file),
                           std::istreambuf_iterator<char>{});
    }
    assert(copied_prefix==source_prefix);
    assert(!publish_gro2_segment_archive_v1(archive_path,segment_frames,*cut,wal));
    assert(wal.healthy() && std::filesystem::file_size(source)==(sealed_frames+1)*frame_bytes);
  }
  {
    gtrader::runtime::HotPathIoScopeV1 guard;
    assert(!verify_gro2_segment_archive_v1(*archive));
  }
  assert(verify_gro2_segment_archive_v1(*archive));
  auto reordered=*archive;
  std::swap(reordered.segments[0],reordered.segments[1]);
  assert(!verify_gro2_segment_archive_v1(reordered));

  // One cut loses a segment mid-write. The other finishes all segments
  // and loses the catalog mid-write. Neither can produce a receipt.
  for (const bool catalog_failure:{false,true}) {
    const auto incomplete=directory/(catalog_failure ? "partial-catalog" : "partial-seal");
    const auto limit_bytes=static_cast<rlim_t>(catalog_failure ? frame_bytes : 200);
    const pid_t child=::fork();
    assert(child>=0);
    if (child==0) {
      if (!verify_gro2_segment_archive_v1(*archive)) ::_exit(2);
      const struct rlimit limit{limit_bytes,limit_bytes};
      if (::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
          ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(3);
      Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
      if (!wal.healthy()) ::_exit(4);
      ::_exit(publish_gro2_segment_archive_v1(
          incomplete,catalog_failure ? 1 : segment_frames,*cut,wal) ? 5 : 0);
    }
    int status{};
    assert(::waitpid(child,&status,0)==child);
    assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
    if (catalog_failure) {
      assert(std::filesystem::file_size(incomplete/"8.gro2")==frame_bytes);
      assert(std::filesystem::file_size(incomplete/"catalog.g2a")<80+sealed_frames*48);
    } else {
      assert(std::filesystem::file_size(incomplete/"0.gro2")<segment_frames*frame_bytes);
      assert(!std::filesystem::exists(incomplete/"catalog.g2a"));
    }
  }
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    assert(verify_gro2_prefix_checkpoint_v1(*cut,wal));
    assert(std::filesystem::file_size(source)==(sealed_frames+1)*frame_bytes);
  }
  std::filesystem::rename(source,directory/"retained-archive-source.gro2");
  std::filesystem::rename(checkpoint,directory/"retained-archive-source.g2p");
  assert(verify_gro2_segment_archive_v1(*archive));

  const auto segment=archive_path/"0.gro2";
  const auto displaced=directory/"sealed-displaced.gro2";
  std::filesystem::rename(segment,displaced);
  assert(!verify_gro2_segment_archive_v1(*archive));
  std::filesystem::copy_file(displaced,segment);
  assert(!verify_gro2_segment_archive_v1(*archive));
  std::filesystem::rename(displaced,segment);
  assert(verify_gro2_segment_archive_v1(*archive));
  std::filesystem::rename(segment,displaced);
  std::filesystem::create_symlink(displaced,segment);
  assert(!verify_gro2_segment_archive_v1(*archive));
  std::filesystem::remove(segment);
  std::filesystem::rename(displaced,segment);
  assert(verify_gro2_segment_archive_v1(*archive));
  std::filesystem::permissions(segment,std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);
  auto changed=ready;
  ++changed.fields[12];
  const auto frame=encode_gro2(changed);
  const auto original=encode_gro2(ready);
  assert(frame && original);
  {
    std::fstream file(segment,std::ios::binary|std::ios::in|std::ios::out);
    file.write(reinterpret_cast<const char*>(frame->data()),frame->size());
    file.flush();
    assert(file && !verify_gro2_segment_archive_v1(*archive));
    file.seekp(0);
    file.write(reinterpret_cast<const char*>(original->data()),original->size());
    file.flush();
    assert(file && verify_gro2_segment_archive_v1(*archive));
  }
  const auto last=archive_path/"2.gro2";
  const auto displaced_last=directory/"sealed-displaced-last.gro2";
  std::filesystem::rename(last,displaced_last);
  assert(!verify_gro2_segment_archive_v1(*archive));
  std::filesystem::rename(displaced_last,last);
  assert(verify_gro2_segment_archive_v1(*archive));

  const auto catalog=archive_path/"catalog.g2a";
  const auto displaced_catalog=directory/"sealed-displaced-catalog.g2a";
  std::filesystem::rename(catalog,displaced_catalog);
  std::filesystem::create_symlink(displaced_catalog,catalog);
  assert(!verify_gro2_segment_archive_v1(*archive));
  std::filesystem::remove(catalog);
  std::filesystem::rename(displaced_catalog,catalog);
  assert(verify_gro2_segment_archive_v1(*archive));
  const auto displaced_directory=directory/"sealed-displaced-directory";
  std::filesystem::rename(archive_path,displaced_directory);
  std::filesystem::copy(displaced_directory,archive_path,
                        std::filesystem::copy_options::recursive);
  assert(!verify_gro2_segment_archive_v1(*archive));
  std::filesystem::remove_all(archive_path);
  std::filesystem::rename(displaced_directory,archive_path);
  assert(verify_gro2_segment_archive_v1(*archive));
  std::filesystem::permissions(catalog,std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);
  {
    std::fstream file(catalog,std::ios::binary|std::ios::in|std::ios::out);
    file.seekp(4);
    file.put(1);
    file.flush();
    assert(file && !verify_gro2_segment_archive_v1(*archive));
    file.seekp(4);
    file.put(0);
    file.flush();
    assert(file && verify_gro2_segment_archive_v1(*archive));
  }
  std::filesystem::resize_file(catalog,80);
  assert(!verify_gro2_segment_archive_v1(*archive));
}

void verify_split_history(const std::filesystem::path& directory,
                          const Gro2RecordV1& ready) {
  const auto source=directory/"split-source.gro2";
  const auto prefix=directory/"split-source.g2p";
  const auto archive_path=directory/"split-archive";
  const auto tail=directory/"split-tail.gro2";
  const auto plan=ready.fields[0];
  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  std::optional<Gro2SplitSnapshotV1> snapshot;
  std::optional<Gro2SegmentArchiveV1> fault_archive;
  std::optional<Gro2UnknownEvidenceV1> original;
  auto second=ready;
  ++second.fields[0];
  ++second.fields[10];
  auto third=second;
  ++third.fields[0];
  ++third.fields[10];
  bool fail_source_sync=false;
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::CreateNew,[&](int fd) {
      return fail_source_sync ? -1 : ::fsync(fd);
    });
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    assert(wal.append_ready(second)==Gro2ReadyStatusV1::Appended);
    assert(wal.append_unknown(second.fields[0])==Gro2UnknownStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(prefix,wal);
    if (!checkpoint) {
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest;
      assert(!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest));
      return;
    }
    const auto archive=publish_gro2_segment_archive_v1(archive_path,2,*checkpoint,wal);
    assert(archive && archive->segments.size()==2);
    fault_archive=publish_gro2_segment_archive_v1(
        directory/"split-fault-archive",3,*checkpoint,wal);
    assert(fault_archive);
    fail_source_sync=true;
    assert(!publish_gro2_split_snapshot_v1(tail,*archive,wal));
    assert(!std::filesystem::exists(tail));
    fail_source_sync=false;
    const auto empty_path=directory/"split-empty.gro2";
    const auto empty=publish_gro2_split_snapshot_v1(empty_path,*archive,wal);
    assert(empty && empty->continuation_bytes==0 &&
           std::filesystem::file_size(empty_path)==0);
    assert(!recover_gro2_split_unknown_v1(*empty,plan));
    const auto in_archive=recover_gro2_split_unknown_v1(*empty,second.fields[0]);
    assert(in_archive && in_archive->ready_offset==frame_bytes &&
           in_archive->unknown_offset==2*frame_bytes);

    assert(wal.append_unknown(plan)==Gro2UnknownStatusV1::Appended);
    assert(wal.append_ready(third)==Gro2ReadyStatusV1::Appended);
    original=wal.capture_unknown(plan);
    assert(original && original->ready_offset==0 &&
           original->unknown_offset==3*frame_bytes);
    {
      gtrader::runtime::HotPathIoScopeV1 guard;
      assert(!publish_gro2_split_snapshot_v1(tail,*archive,wal));
    }
    assert(!std::filesystem::exists(tail));
    snapshot=publish_gro2_split_snapshot_v1(tail,*archive,wal);
    assert(snapshot && snapshot->continuation_bytes==2*frame_bytes &&
           std::filesystem::file_size(tail)==2*frame_bytes);
    assert(!publish_gro2_split_snapshot_v1(tail,*archive,wal));

    assert(wal.append_unknown(third.fields[0])==Gro2UnknownStatusV1::Appended);
    const auto oversized=directory/"split-oversized.gro2";
    assert(!publish_gro2_split_snapshot_v1(oversized,*archive,wal));
    assert(!std::filesystem::exists(oversized) &&
           std::filesystem::file_size(source)==6*frame_bytes &&
           wal.healthy());
  }
  const auto short_path=directory/"split-short.gro2";
  const pid_t writer=::fork();
  assert(writer>=0);
  if (writer==0) {
    const struct rlimit limit{100,100};
    if (::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
        ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(2);
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    if (!wal.healthy()) ::_exit(3);
    ::_exit(publish_gro2_split_snapshot_v1(short_path,*fault_archive,wal) ? 4 : 0);
  }
  int writer_status{};
  assert(::waitpid(writer,&writer_status,0)==writer && WIFEXITED(writer_status) &&
         WEXITSTATUS(writer_status)==0);
  assert(std::filesystem::file_size(short_path)<3*frame_bytes &&
         std::filesystem::file_size(source)==6*frame_bytes);
  std::filesystem::rename(source,directory/"retained-split-source.gro2");
  std::filesystem::rename(prefix,directory/"retained-split-source.g2p");
  const auto recovered=recover_gro2_split_unknown_v1(*snapshot,plan);
  assert(recovered && recovered->path==original->path &&
         recovered->device==original->device && recovered->inode==original->inode &&
         recovered->ready_offset==original->ready_offset &&
         recovered->unknown_offset==original->unknown_offset &&
         recovered->ready.version==original->ready.version &&
         recovered->ready.fields==original->ready.fields &&
         recovered->unknown.version==original->unknown.version &&
         recovered->unknown.fields==original->unknown.fields);
  const pid_t child=::fork();
  assert(child>=0);
  if (child==0) {
    const auto replay=recover_gro2_split_unknown_v1(*snapshot,plan);
    ::_exit(replay && replay->inode==original->inode &&
            replay->unknown_offset==original->unknown_offset ? 0 : 1);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
  const auto archived_pair=recover_gro2_split_unknown_v1(*snapshot,second.fields[0]);
  assert(archived_pair && archived_pair->ready_offset==frame_bytes &&
         archived_pair->unknown_offset==2*frame_bytes);
  assert(!recover_gro2_split_unknown_v1(*snapshot,third.fields[0]));
  {
    gtrader::runtime::HotPathIoScopeV1 guard;
    assert(!recover_gro2_split_unknown_v1(*snapshot,plan));
  }

  const auto historical=archive_path/"0.gro2";
  const auto moved=directory/"split-moved-prefix.gro2";
  std::filesystem::rename(historical,moved);
  assert(!recover_gro2_split_unknown_v1(*snapshot,plan));
  std::filesystem::rename(moved,historical);
  const auto moved_tail=directory/"split-moved-tail.gro2";
  std::filesystem::rename(tail,moved_tail);
  std::filesystem::copy_file(moved_tail,tail);
  assert(!recover_gro2_split_unknown_v1(*snapshot,plan));
  std::filesystem::rename(moved_tail,tail);
  assert(recover_gro2_split_unknown_v1(*snapshot,plan));

  std::filesystem::permissions(tail,std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);
  auto invalid=original->unknown;
  invalid.fields[0]=third.fields[0]+1;
  const auto invalid_frame=encode_gro2(invalid);
  assert(invalid_frame);
  {
    std::fstream file(tail,std::ios::binary|std::ios::in|std::ios::out);
    file.seekp(static_cast<std::streamoff>(frame_bytes));
    file.write(reinterpret_cast<const char*>(invalid_frame->data()),invalid_frame->size());
    file.flush();
    assert(file && !recover_gro2_split_unknown_v1(*snapshot,plan));

    // Even a matching digest cannot make an Unknown without a prior Ready
    // valid. This fixture adjusts the expected digest to reach replay checks.
    std::array<std::uint8_t,2*frame_bytes> tail_image{};
    file.seekg(0);
    file.read(reinterpret_cast<char*>(tail_image.data()),tail_image.size());
    assert(file);
    auto invalid_receipt=*snapshot;
    assert(gtrader::runtime::plugin_sha256_bytes_v1(
        tail_image,invalid_receipt.continuation.sha256));
    assert(!recover_gro2_split_unknown_v1(invalid_receipt,plan));

    // Duplicate Ready tokens are invalid even across archive and suffix.
    auto duplicate_token=third;
    duplicate_token.fields[10]=ready.fields[10];
    const auto duplicate_frame=encode_gro2(duplicate_token);
    assert(duplicate_frame);
    file.seekp(static_cast<std::streamoff>(frame_bytes));
    file.write(reinterpret_cast<const char*>(duplicate_frame->data()),duplicate_frame->size());
    file.flush();
    file.seekg(0);
    file.read(reinterpret_cast<char*>(tail_image.data()),tail_image.size());
    assert(file && gtrader::runtime::plugin_sha256_bytes_v1(
        tail_image,invalid_receipt.continuation.sha256));
    assert(!recover_gro2_split_unknown_v1(invalid_receipt,plan));
  }
}

void verify_writer_retirement(const std::filesystem::path& directory,
                              const Gro2RecordV1& ready) {
  const auto source=directory/"retirement-source.gro2";
  const auto marker=directory/"retirement-source.gro2.g2w";
  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  std::optional<Gro2WriterRetirementV1> receipt;
  std::optional<Gro2SplitSnapshotV1> stale;
  {
    Gro2WalV1 wal(source);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(
        directory/"retirement-source.g2p",wal);
    if (!checkpoint) {
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest;
      assert(!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest));
      return;
    }
    const auto archive=publish_gro2_segment_archive_v1(
        directory/"retirement-parts",2,*checkpoint,wal);
    assert(archive);
    stale=publish_gro2_split_snapshot_v1(directory/"retirement-stale.gro2",*archive,wal);
    assert(stale && wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    assert(!retire_gro2_writer_v1(*stale,wal) && !std::filesystem::exists(marker));
    const auto split=publish_gro2_split_snapshot_v1(
        directory/"retirement-continuation.gro2",*archive,wal);
    assert(split);
    const auto alias=directory/"retirement-alias.gro2";
    std::filesystem::create_hard_link(source,alias);
    assert(!retire_gro2_writer_v1(*split,wal) && !std::filesystem::exists(marker));
    assert(std::filesystem::remove(alias));
    {
      gtrader::runtime::HotPathIoScopeV1 guard;
      assert(!retire_gro2_writer_v1(*split,wal));
    }
    receipt=retire_gro2_writer_v1(*split,wal);
    assert(receipt && wal.status()==Gro2WalStatusV1::Retired &&
           std::filesystem::file_size(marker)==40);
    assert(!wal.healthy() && wal.append_ready(ready)==Gro2ReadyStatusV1::Unavailable &&
           wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Unavailable);
    assert(!acquire_gro2_split_writer_v1(*receipt));
    Gro2WalV1 blocked(source,Gro2WalOpenModeV1::RecoverExisting);
    assert(blocked.status()==Gro2WalStatusV1::Retired);
  }
  const auto read_source=[&] {
    std::ifstream file(source,std::ios::binary);
    assert(file);
    return std::vector<char>(std::istreambuf_iterator<char>(file),{});
  };
  const auto original=read_source();
  assert(original.size()==2*frame_bytes);
  for (const auto mode:{Gro2WalOpenModeV1::CreateIfMissing,
                       Gro2WalOpenModeV1::CreateNew,
                       Gro2WalOpenModeV1::RecoverExisting}) {
    Gro2WalV1 blocked(source,mode);
    assert(blocked.status()==Gro2WalStatusV1::Retired);
  }
  auto wrong_receipt=*receipt;
  wrong_receipt.snapshot=*stale;
  assert(!acquire_gro2_split_writer_v1(wrong_receipt));
  {
    gtrader::runtime::HotPathIoScopeV1 guard;
    assert(!acquire_gro2_split_writer_v1(*receipt));
  }
  int witness[2]{};
  assert(::pipe(witness)==0);
  const pid_t owner=::fork();
  assert(owner>=0);
  if (owner==0) {
    ::close(witness[0]);
    const auto lease=acquire_gro2_split_writer_v1(*receipt);
    if (!lease || !lease->owns_writer_lock()) ::_exit(2);
    const char okay='L';
    if (::write(witness[1],&okay,1)!=1) ::_exit(3);
    for (;;) ::pause();
  }
  ::close(witness[1]);
  struct pollfd readable{witness[0],POLLIN,0};
  char acquired{};
  const bool witnessed=::poll(&readable,1,10000)==1 && (readable.revents&POLLIN) &&
      ::read(witness[0],&acquired,1)==1 && acquired=='L';
  ::close(witness[0]);
  const bool denied=witnessed && !acquire_gro2_split_writer_v1(*receipt);
  const auto killed=::kill(owner,SIGKILL);
  int status{};
  const auto reaped=::waitpid(owner,&status,0);
  assert(witnessed && denied && killed==0 && reaped==owner &&
         WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  const auto recovered_receipt=recover_gro2_writer_retirement_v1(receipt->snapshot);
  assert(recovered_receipt && recovered_receipt->marker.device==receipt->marker.device &&
         recovered_receipt->marker.inode==receipt->marker.inode);
  {
    const auto recovered=acquire_gro2_split_writer_v1(*recovered_receipt);
    assert(recovered && recovered->owns_writer_lock());
    const pid_t inherited=::fork();
    assert(inherited>=0);
    if (inherited==0) ::_exit(recovered->owns_writer_lock() ? 5 : 0);
    assert(::waitpid(inherited,&status,0)==inherited && WIFEXITED(status) &&
           WEXITSTATUS(status)==0);
  }
  const auto displaced=directory/"retirement-displaced.gro2";
  std::filesystem::rename(source,displaced);
  {
    Gro2WalV1 blocked(source);
    assert(blocked.status()==Gro2WalStatusV1::Retired &&
           !std::filesystem::exists(source));
    assert(!acquire_gro2_split_writer_v1(*receipt));
  }
  std::filesystem::rename(displaced,source);
  {
    std::fstream file(source,std::ios::binary|std::ios::in|std::ios::out);
    file.put(static_cast<char>(original.front()^1));
    file.flush();
    assert(file && !acquire_gro2_split_writer_v1(*receipt));
    assert(!recover_gro2_writer_retirement_v1(receipt->snapshot));
    file.seekp(0);
    file.put(original.front());
    file.flush();
    assert(file && acquire_gro2_split_writer_v1(*receipt));
  }
  std::filesystem::permissions(marker,std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);
  {
    std::fstream file(marker,std::ios::binary|std::ios::in|std::ios::out);
    file.put('X');
    file.flush();
    assert(file && !acquire_gro2_split_writer_v1(*receipt) &&
           !recover_gro2_writer_retirement_v1(receipt->snapshot));
    file.seekp(0);
    file.put('G');
    file.flush();
    assert(file && acquire_gro2_split_writer_v1(*receipt));
  }
  std::filesystem::resize_file(marker,12);
  assert(!acquire_gro2_split_writer_v1(*receipt) &&
         !recover_gro2_writer_retirement_v1(receipt->snapshot) &&
         read_source()==original);
  Gro2WalV1 blocked(source);
  assert(blocked.status()==Gro2WalStatusV1::Retired);
}

void verify_unreturned_retirement(const std::filesystem::path& directory,
                                  const Gro2RecordV1& ready) {
  const auto source=directory/"unreturned-retirement.gro2";
  const auto marker=directory/"unreturned-retirement.gro2.g2w";
  const auto active=directory/"unreturned-continuation.gro2";
  bool disturb=false;
  char first{};
  std::optional<Gro2SplitSnapshotV1> split;
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::CreateNew,[&](int fd) {
      const auto synced=::fsync(fd);
      if (synced==0 && disturb) {
        std::fstream file(active,std::ios::binary|std::ios::in|std::ios::out);
        file.put(static_cast<char>(first^1));
        file.flush();
        assert(file);
        disturb=false;
      }
      return synced;
    });
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(
        directory/"unreturned-retirement.g2p",wal);
    if (!checkpoint) {
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest;
      assert(!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest));
      return;
    }
    const auto archive=publish_gro2_segment_archive_v1(
        directory/"unreturned-parts",2,*checkpoint,wal);
    assert(archive && wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    split=publish_gro2_split_snapshot_v1(active,*archive,wal);
    assert(split);
    std::filesystem::permissions(active,std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    {
      std::ifstream file(active,std::ios::binary);
      file.get(first);
      assert(file);
    }
    disturb=true;
    assert(!retire_gro2_writer_v1(*split,wal) && !disturb &&
           wal.status()==Gro2WalStatusV1::Retired &&
           std::filesystem::file_size(marker)==40);
  }
  assert(!recover_gro2_writer_retirement_v1(*split));
  {
    std::fstream file(active,std::ios::binary|std::ios::in|std::ios::out);
    file.put(first);
    file.flush();
    assert(file);
  }
  const auto recovered=recover_gro2_writer_retirement_v1(*split);
  assert(recovered && acquire_gro2_split_writer_v1(*recovered));
  Gro2WalV1 old(source);
  assert(old.status()==Gro2WalStatusV1::Retired);
}

void verify_long_legacy_writer_name(const std::filesystem::path& directory,
                                    const Gro2RecordV1& ready) {
  const auto limit=::pathconf(directory.c_str(),_PC_NAME_MAX);
  assert(limit>0);
  const auto source=directory/std::string(static_cast<std::size_t>(limit),'b');
  {
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::CreateNew);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
  }
  Gro2WalV1 recovered(source,Gro2WalOpenModeV1::RecoverExisting);
  assert(recovered.healthy() && recovered.plan_status(ready.fields[0])==Gro2PlanStatusV1::Ready);
  auto invalid=directory.native();
  invalid.push_back('\0');
  invalid+="/nul-writer.gro2";
  Gro2WalV1 rejected(std::filesystem::path(invalid),Gro2WalOpenModeV1::CreateNew);
  assert(rejected.status()==Gro2WalStatusV1::IoError &&
         !std::filesystem::exists(directory/"nul-writer.gro2"));
}

void verify_partial_retirement(const std::filesystem::path& directory,
                               const Gro2RecordV1& ready) {
  const auto source=directory/"partial-retirement-source.gro2";
  const auto marker=directory/"partial-retirement-source.gro2.g2w";
  std::optional<Gro2SplitSnapshotV1> split;
  {
    Gro2WalV1 wal(source);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(
        directory/"partial-retirement-source.g2p",wal);
    if (!checkpoint) {
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest;
      assert(!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest));
      return;
    }
    const auto archive=publish_gro2_segment_archive_v1(
        directory/"partial-retirement-parts",2,*checkpoint,wal);
    assert(archive && wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    split=publish_gro2_split_snapshot_v1(
        directory/"partial-retirement-continuation.gro2",*archive,wal);
    assert(split);
  }
  const pid_t writer=::fork();
  assert(writer>=0);
  if (writer==0) {
    const struct rlimit limit{12,12};
    if (::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
        ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(2);
    Gro2WalV1 wal(source,Gro2WalOpenModeV1::RecoverExisting);
    if (!wal.healthy()) ::_exit(3);
    if (retire_gro2_writer_v1(*split,wal) ||
        wal.status()!=Gro2WalStatusV1::Retired) ::_exit(4);
    ::_exit(0);
  }
  int status{};
  assert(::waitpid(writer,&status,0)==writer && WIFEXITED(status) &&
         WEXITSTATUS(status)==0);
  assert(std::filesystem::file_size(marker)<40 &&
         std::filesystem::file_size(source)==2*Gro2FrameV1{}.size());
  assert(!recover_gro2_writer_retirement_v1(*split));
  Gro2WalV1 rejected(source);
  assert(rejected.status()==Gro2WalStatusV1::Retired);
}

void verify_mutable_continuation(const std::filesystem::path& directory,
                                 const Gro2RecordV1& ready) {
  const auto source=directory/"mutable-origin.gro2";
  const auto active=directory/"mutable-origin.gro2.g2s";
  const auto marker=directory/"mutable-origin.gro2.g2s.g2w";
  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  std::optional<Gro2WriterRetirementV1> retirement;
  auto second=ready;
  ++second.fields[0];
  ++second.fields[10];
  auto third=second;
  ++third.fields[0];
  ++third.fields[10];
  {
    Gro2WalV1 wal(source);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(
        directory/"mutable-prefix.g2p",wal);
    if (!checkpoint) {
      const std::array<std::uint8_t,1> probe{1};
      std::array<std::uint8_t,32> digest;
      assert(!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest));
      return;
    }
    const auto archive=publish_gro2_segment_archive_v1(
        directory/"mutable-archive",2,*checkpoint,wal);
    assert(archive && wal.append_ready(second)==Gro2ReadyStatusV1::Appended);
    const auto split=publish_gro2_split_snapshot_v1(
        directory/"mutable-frozen-tail.gro2",*archive,wal);
    assert(split);
    retirement=retire_gro2_writer_v1(*split,wal);
    assert(retirement);
    Gro2WalV1 blocked(*retirement,Gro2WalOpenModeV1::CreateNew);
    assert(!blocked.healthy() && !std::filesystem::exists(active));
  }
  {
    Gro2WalV1 resumed(*retirement,Gro2WalOpenModeV1::RecoverExisting);
    assert(!resumed.healthy() && !std::filesystem::exists(active));
    Gro2WalV1 implicit(*retirement,Gro2WalOpenModeV1::CreateIfMissing);
    assert(!implicit.healthy() && !std::filesystem::exists(active));
  }
  std::vector<char> old_bytes;
  {
    std::ifstream file(source,std::ios::binary);
    old_bytes.assign(std::istreambuf_iterator<char>(file),{});
  }
  std::optional<Gro2ContinuationCutV1> committed;
  const pid_t child=::fork();
  assert(child>=0);
  if (child==0) {
    Gro2WalV1 writer(*retirement,Gro2WalOpenModeV1::CreateNew);
    assert(writer.healthy() && std::filesystem::file_size(active)==0 &&
           std::filesystem::file_size(marker)==96);
    const auto empty=writer.capture_continuation_cut();
    assert(empty && empty->active.byte_cut==0 &&
           empty->logical_base==2*frame_bytes);
    Gro2WalV1 legacy(active,Gro2WalOpenModeV1::RecoverExisting);
    assert(legacy.status()==Gro2WalStatusV1::Retired);
    Gro2WalV1 busy(*retirement,Gro2WalOpenModeV1::RecoverExisting);
    assert(!busy.healthy());
    assert(writer.append_ready(second)==Gro2ReadyStatusV1::Replay);
    assert(writer.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    assert(writer.append_ready(third)==Gro2ReadyStatusV1::Appended);
    assert(writer.append_unknown(third.fields[0])==Gro2UnknownStatusV1::SegmentFull);
    auto fourth=third;
    ++fourth.fields[0];
    ++fourth.fields[10];
    assert(writer.append_ready(fourth)==Gro2ReadyStatusV1::SegmentFull);
    assert(writer.append_ready(third)==Gro2ReadyStatusV1::Replay && writer.healthy());
    assert(writer.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::AlreadyUnknown);
    assert(std::filesystem::file_size(active)==2*frame_bytes);
    ::kill(::getpid(),SIGKILL);
    ::_exit(2);
  }
  int result{};
  assert(::waitpid(child,&result,0)==child && WIFSIGNALED(result) &&
         WTERMSIG(result)==SIGKILL);
  {
    Gro2WalV1 duplicate(*retirement,Gro2WalOpenModeV1::CreateNew);
    assert(!duplicate.healthy());
  }
  {
    Gro2WalV1 resumed(*retirement,Gro2WalOpenModeV1::RecoverExisting);
    assert(resumed.healthy() && resumed.ready(third.fields[0])->fields==third.fields);
    committed=resumed.capture_continuation_cut();
    assert(committed && committed->active.byte_cut==2*frame_bytes &&
           committed->logical_base==2*frame_bytes);
    const auto evidence=resumed.capture_unknown(ready.fields[0]);
    assert(evidence && evidence->path==source &&
           evidence->device==retirement->snapshot.archive.source.device &&
           evidence->inode==retirement->snapshot.archive.source.inode &&
           evidence->ready_offset==0 && evidence->unknown_offset==2*frame_bytes &&
           evidence->ready.fields==ready.fields);
    {
      gtrader::runtime::HotPathIoScopeV1 guard;
      assert(!resumed.healthy());
      assert(!resumed.capture_continuation_cut());
      assert(resumed.append_ready(third)==Gro2ReadyStatusV1::Unavailable);
    }
    const auto historical=retirement->snapshot.archive.path/"0.gro2";
    const auto displaced=directory/"mutable-displaced-archive.gro2";
    std::filesystem::rename(historical,displaced);
    assert(!resumed.healthy() && resumed.append_ready(third)==Gro2ReadyStatusV1::Unavailable);
    std::filesystem::rename(displaced,historical);
    assert(resumed.healthy());
  }
  {
    Gro2WalV1 confirmed(*retirement,*committed);
    assert(confirmed.healthy() && confirmed.ready(third.fields[0]));
  }
  {
    auto earlier=*committed;
    earlier.active.byte_cut=0;
    earlier.active.sha256.fill(0);
    Gro2WalV1 extended(*retirement,earlier);
    assert(extended.healthy() && extended.ready(third.fields[0]));
  }
  {
    auto invalid=*committed;
    ++invalid.logical_base;
    Gro2WalV1 denied(*retirement,invalid);
    assert(denied.status()==Gro2WalStatusV1::Corrupt);
  }
  {
    auto invalid=*committed;
    ++invalid.activation_marker.inode;
    Gro2WalV1 denied(*retirement,invalid);
    assert(denied.status()==Gro2WalStatusV1::Corrupt);
  }
  {
    auto invalid=*committed;
    ++invalid.active.inode;
    Gro2WalV1 denied(*retirement,invalid);
    assert(denied.status()==Gro2WalStatusV1::Corrupt);
  }
  Gro2FrameV1 last_frame{};
  {
    std::ifstream file(active,std::ios::binary);
    file.seekg(frame_bytes);
    file.read(reinterpret_cast<char*>(last_frame.data()),last_frame.size());
    assert(file);
  }
  std::filesystem::resize_file(active,frame_bytes);
  {
    Gro2WalV1 rolled_back(*retirement,*committed);
    assert(rolled_back.status()==Gro2WalStatusV1::Corrupt);
  }
  assert(std::filesystem::file_size(active)==frame_bytes);
  auto rewritten=third;
  rewritten.fields[0]++;
  const auto other=encode_gro2(rewritten);
  assert(other);
  {
    std::ofstream file(active,std::ios::binary|std::ios::app);
    file.write(reinterpret_cast<const char*>(other->data()),other->size());
    assert(file);
  }
  {
    Gro2WalV1 changed(*retirement,*committed);
    assert(changed.status()==Gro2WalStatusV1::Corrupt);
  }
  {
    std::fstream file(active,std::ios::binary|std::ios::in|std::ios::out);
    file.seekp(frame_bytes);
    file.write(reinterpret_cast<const char*>(last_frame.data()),last_frame.size());
    assert(file);
  }
  {
    Gro2WalV1 restored(*retirement,*committed);
    assert(restored.healthy() && restored.ready(third.fields[0]));
  }
  const auto moved=directory/"mutable-displaced.gro2";
  std::filesystem::rename(active,moved);
  std::filesystem::copy_file(moved,active);
  {
    Gro2WalV1 replaced(*retirement,Gro2WalOpenModeV1::RecoverExisting);
    assert(!replaced.healthy());
  }
  std::filesystem::rename(moved,active);
  const auto moved_marker=directory/"mutable-displaced.g2w";
  std::filesystem::rename(marker,moved_marker);
  std::filesystem::copy_file(moved_marker,marker);
  {
    Gro2WalV1 replaced(*retirement,Gro2WalOpenModeV1::RecoverExisting);
    assert(!replaced.healthy());
  }
  std::filesystem::rename(moved_marker,marker);
  {
    std::ifstream file(source,std::ios::binary);
    const std::vector<char> bytes(std::istreambuf_iterator<char>(file),{});
    assert(bytes==old_bytes);
  }
  std::filesystem::resize_file(active,frame_bytes+3);
  Gro2WalV1 incomplete(*retirement,Gro2WalOpenModeV1::RecoverExisting);
  assert(incomplete.status()==Gro2WalStatusV1::UncertainTail &&
         std::filesystem::file_size(active)==frame_bytes+3);
}

void verify_mutable_continuation_faults(const std::filesystem::path& directory,
                                       const Gro2RecordV1& ready) {
  const std::array<std::uint8_t,1> probe{1};
  std::array<std::uint8_t,32> digest;
  if (!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest)) return;

  const auto retire=[&](const std::filesystem::path& root) {
    assert(std::filesystem::create_directory(root));
    Gro2WalV1 wal(root/"source.gro2");
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(root/"cut.g2p",wal);
    assert(checkpoint);
    const auto archive=publish_gro2_segment_archive_v1(root/"archive",2,*checkpoint,wal);
    assert(archive && wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    const auto snapshot=publish_gro2_split_snapshot_v1(root/"frozen.gro2",*archive,wal);
    assert(snapshot);
    const auto receipt=retire_gro2_writer_v1(*snapshot,wal);
    assert(receipt);
    return *receipt;
  };
  auto next=ready;
  ++next.fields[0];
  ++next.fields[10];
  {
    const auto root=directory/"partial-activation";
    const auto receipt=retire(root);
    const pid_t child=::fork();
    assert(child>=0);
    if (child==0) {
      const struct rlimit limit{12,12};
      if (::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
          ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(2);
      Gro2WalV1 writer(receipt,Gro2WalOpenModeV1::CreateNew);
      ::_exit(writer.healthy() ? 3 : 0);
    }
    int result{};
    assert(::waitpid(child,&result,0)==child && WIFEXITED(result) &&
           WEXITSTATUS(result)==0);
    const auto active=root/"source.gro2.g2s";
    assert(std::filesystem::file_size(root/"source.gro2.g2s.g2w")==12 &&
           std::filesystem::file_size(active)==0);
    Gro2WalV1 legacy(active,Gro2WalOpenModeV1::RecoverExisting);
    assert(legacy.status()==Gro2WalStatusV1::Retired);
    Gro2WalV1 retry(receipt,Gro2WalOpenModeV1::CreateNew);
    assert(!retry.healthy());
    Gro2WalV1 recover(receipt,Gro2WalOpenModeV1::RecoverExisting);
    assert(!recover.healthy() && std::filesystem::file_size(active)==0);
  }
  {
    const auto root=directory/"partial-active-frame";
    const auto receipt=retire(root);
    const pid_t child=::fork();
    assert(child>=0);
    if (child==0) {
      Gro2WalV1 writer(receipt,Gro2WalOpenModeV1::CreateNew,{},
          [](int fd,const void* bytes,std::size_t) -> ssize_t {
            if (::write(fd,bytes,13)!=13) ::_exit(2);
            ::kill(::getpid(),SIGKILL);
            ::_exit(3);
          });
      if (!writer.healthy()) ::_exit(4);
      (void)writer.append_ready(next);
      ::_exit(5);
    }
    int result{};
    assert(::waitpid(child,&result,0)==child && WIFSIGNALED(result) &&
           WTERMSIG(result)==SIGKILL);
    Gro2WalV1 recover(receipt,Gro2WalOpenModeV1::RecoverExisting);
    assert(recover.status()==Gro2WalStatusV1::UncertainTail &&
           std::filesystem::file_size(root/"source.gro2.g2s")==13);
  }
  {
    const auto root=directory/"post-sync-archive-change";
    const auto receipt=retire(root);
    const auto historical=root/"archive"/"0.gro2";
    std::filesystem::permissions(historical,std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    char original{};
    {
      std::ifstream file(historical,std::ios::binary);
      file.get(original);
      assert(file);
    }
    bool disturb=false;
    bool fail_sync=false;
    {
      Gro2WalV1 writer(receipt,Gro2WalOpenModeV1::CreateNew,[&](int fd) {
        if (fail_sync) return -1;
        const auto result=::fsync(fd);
        if (result==0 && disturb) {
          std::fstream file(historical,std::ios::binary|std::ios::in|std::ios::out);
          file.put(static_cast<char>(original^1));
          file.flush();
          assert(file);
        }
        return result;
      });
      assert(writer.healthy());
      struct stat original_source{};
      assert(::stat(receipt.snapshot.source_path.c_str(),&original_source)==0);
      archive_reads=ArchiveReadProbe{original_source.st_dev,original_source.st_ino,0};
      const auto evidence=writer.capture_unknown(ready.fields[0]);
      assert(evidence && evidence->ready_offset==0 &&
             evidence->unknown_offset==Gro2FrameV1{}.size() &&
             evidence->path==root/"source.gro2");
      assert(archive_reads->bytes==2*static_cast<std::size_t>(original_source.st_size));
      archive_reads.reset();
      fail_sync=true;
      assert(!writer.capture_unknown(ready.fields[0]) && writer.healthy());
      assert(!writer.capture_continuation_cut() && writer.healthy());
      fail_sync=false;
      const auto restore_history=[&] {
        disturb=false;
        std::fstream file(historical,std::ios::binary|std::ios::in|std::ios::out);
        file.put(original);
        file.flush();
        assert(file && writer.healthy());
      };
      disturb=true;
      assert(!writer.capture_unknown(ready.fields[0]) && !writer.healthy());
      restore_history();
      disturb=true;
      assert(!writer.capture_continuation_cut() && !writer.healthy());
      restore_history();
      disturb=true;
      assert(writer.append_ready(next)==Gro2ReadyStatusV1::IoError &&
             writer.status()==Gro2WalStatusV1::IoError && !writer.healthy());
    }
    Gro2WalV1 bad_history(receipt,Gro2WalOpenModeV1::RecoverExisting);
    assert(!bad_history.healthy());
    {
      std::fstream file(historical,std::ios::binary|std::ios::in|std::ios::out);
      file.put(original);
      file.flush();
      assert(file);
    }
    std::optional<Gro2ContinuationCutV1> before_extension;
    {
      Gro2WalV1 recover(receipt,Gro2WalOpenModeV1::RecoverExisting);
      assert(recover.healthy() && recover.append_ready(next)==Gro2ReadyStatusV1::Replay);
      before_extension=recover.capture_continuation_cut();
      assert(before_extension && before_extension->active.byte_cut==Gro2FrameV1{}.size());
      assert(recover.append_unknown(next.fields[0])==Gro2UnknownStatusV1::Appended);
    }
    Gro2WalV1 extended(receipt,*before_extension);
    assert(extended.healthy() && extended.unknown(next.fields[0])==true);
  }
}

void verify_durable_cut_store(const std::filesystem::path& directory,
                              const Gro2RecordV1& ready) {
  const std::array<std::uint8_t,1> probe{1};
  std::array<std::uint8_t,32> digest;
  if (!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest)) return;
  const auto root=directory/"durable-cut";
  assert(std::filesystem::create_directory(root));
  std::optional<Gro2WriterRetirementV1> retirement;
  {
    Gro2WalV1 wal(root/"origin.gro2");
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto prefix=publish_gro2_prefix_checkpoint_v1(root/"cut.g2p",wal);
    assert(prefix);
    const auto archive=publish_gro2_segment_archive_v1(root/"archive",2,*prefix,wal);
    assert(archive);
    const auto split=publish_gro2_split_snapshot_v1(root/"frozen.gro2",*archive,wal);
    assert(split);
    retirement=retire_gro2_writer_v1(*split,wal);
    assert(retirement);
  }
  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  const auto path=directory/"trusted-active-cuts.g2c";
  std::optional<Gro2ContinuationCutStoreReceiptV1> receipt;
  std::optional<Gro2ContinuationCutV1> first,second;
  {
    Gro2WalV1 wal(*retirement,Gro2WalOpenModeV1::CreateNew);
    receipt=publish_gro2_continuation_cut_store_v1(path,wal);
    assert(receipt && receipt->initial.active.byte_cut==0);
    assert(!publish_gro2_continuation_cut_store_v1(path,wal));
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    first=wal.capture_continuation_cut();
    const auto partial=publish_gro2_continuation_cut_store_v1(directory/"partial.g2c",wal);
    assert(partial && partial->initial.active.byte_cut==frame_bytes);
    // Corrupt only the post-sync read, on either side of the trusted
    // prefix / pending record boundary. A later clean read cannot retry it.
    std::array<Gro2ContinuationCutStoreReceiptV1,3> pending_stores{};
    for (unsigned i=0;i<3;++i) {
      auto copy=publish_gro2_continuation_cut_store_v1(
          directory/("cut-seam-"+std::to_string(i)),wal);
      assert(copy);
      pending_stores[i]=*copy;
    }
    auto next=ready;
    ++next.fields[0];
    ++next.fields[10];
    assert(wal.append_ready(next)==Gro2ReadyStatusV1::Appended);
    second=wal.capture_continuation_cut();
    assert(second);
    for (std::size_t i=0;i<pending_stores.size();++i) {
      const auto& copy=pending_stores[i];
      Gro2ContinuationCutStoreV1 live(copy);
      struct stat info{};
      assert(live.latest() && ::stat(copy.path.c_str(),&info)==0 && info.st_size==120);
      archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
      archive_reads->corrupt_after_bytes=120;
      archive_reads->corrupt_offset=std::array{119u,120u,239u}[i];
      archive_reads->max_read=17;
      assert(!live.retain(*second) && archive_reads->bytes==360);
      archive_reads.reset();
      assert(!live.latest() && !live.retain(*second));
    }
    assert(first && second && first->active.byte_cut==frame_bytes &&
           second->active.byte_cut==2*frame_bytes);
    {
      Gro2ContinuationCutStoreV1 seeded(*partial);
      auto gap=*second;
      gap.active.byte_cut+=frame_bytes;
      assert(!seeded.retain(gap) && seeded.retain(*second) && seeded.retain(*second));
      assert(!seeded.retain(*first));
    }
    Gro2ContinuationCutStoreV1 reopened(*partial);
    const auto recovered=reopened.latest();
    assert(recovered && recovered->active.byte_cut==2*frame_bytes &&
           recovered->active.sha256==second->active.sha256);
  }
  const auto record_size=std::filesystem::file_size(path);
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    Gro2ContinuationCutStoreV1 store(*receipt);
    if (!store.latest() || store.retain(*second) ||
        !store.retain(*first) || !store.retain(*first)) ::_exit(2);
    ::kill(::getpid(),SIGKILL);
    ::_exit(3);
  }
  int result{};
  assert(::waitpid(child,&result,0)==child && WIFSIGNALED(result) &&
         WTERMSIG(result)==SIGKILL);
  assert(std::filesystem::file_size(path)==2*record_size);
  {
    Gro2ContinuationCutStoreV1 recovered(*receipt);
    const auto latest=recovered.latest();
    assert(latest && latest->active.byte_cut==frame_bytes &&
           latest->active.sha256==first->active.sha256);
    auto wrong=*second;
    ++wrong.active.inode;
    assert(!recovered.retain(wrong) && !recovered.retain(receipt->initial));
    wrong=*first;
    wrong.active.sha256.front()^=1;
    assert(!recovered.retain(wrong));
    Gro2ContinuationCutStoreV1 concurrent(*receipt);
    assert(!concurrent.latest());
    {
      gtrader::runtime::HotPathIoScopeV1 hot;
      assert(!recovered.latest() && !recovered.retain(*second));
    }
    const auto inherited=::fork();
    assert(inherited>=0);
    if (inherited==0) ::_exit(!recovered.latest() && !recovered.retain(*second) ? 0 : 2);
    assert(::waitpid(inherited,&result,0)==inherited && WIFEXITED(result) &&
           WEXITSTATUS(result)==0);
    assert(recovered.latest()->active.byte_cut==frame_bytes);
  }
  const auto moved=directory/"trusted-active-cuts-moved.g2c";
  std::filesystem::rename(path,moved);
  std::filesystem::copy_file(moved,path);
  {
    Gro2ContinuationCutStoreV1 wrong_file(*receipt);
    assert(!wrong_file.latest());
  }
  std::filesystem::rename(moved,path);
  {
    const auto last_byte=static_cast<std::streamoff>(2*record_size-1);
    std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
    file.seekg(last_byte);
    char saved{};
    file.get(saved);
    assert(file);
    {
      Gro2ContinuationCutStoreV1 live(*receipt);
      assert(live.latest());
      file.seekp(last_byte);
      file.put(static_cast<char>(saved^1));
      file.flush();
      assert(file && !live.latest() && !live.retain(*second));
    }
    {
      Gro2ContinuationCutStoreV1 unreadable(*receipt);
      assert(!unreadable.latest());
    }
    file.seekp(last_byte);
    file.put(saved);
    file.flush();
    assert(file);
  }
  const auto torn=::fork();
  assert(torn>=0);
  if (torn==0) {
    const auto cut=static_cast<rlim_t>(2*record_size+13);
    const struct rlimit limit{cut,cut};
    if (::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
        ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(2);
    Gro2ContinuationCutStoreV1 store(*receipt);
    ::_exit(store.latest() && !store.retain(*second) && !store.latest() ? 0 : 3);
  }
  assert(::waitpid(torn,&result,0)==torn && WIFEXITED(result) &&
         WEXITSTATUS(result)==0);
  Gro2ContinuationCutStoreV1 incomplete(*receipt);
  assert(!incomplete.latest() && std::filesystem::file_size(path)==2*record_size+13);
}

void verify_packed_genesis(const std::filesystem::path& root,Gro2RecordV1 ready) {
  const auto path=root/"fresh"/"routes.gro2";
  const auto raw=encode_gro2(ready);
  std::array<std::uint8_t,32> sha{};
  assert(raw);
  if (!gtrader::runtime::plugin_sha256_bytes_v1(*raw,sha)) {
    assert(!publish_gro2_packed_genesis_v1(path,*raw,sha,4));
    return;
  }
  auto wrong=sha;
  wrong[0]^=1;
  assert(!publish_gro2_packed_genesis_v1(path,*raw,wrong,4));
  assert(!publish_gro2_packed_genesis_v1(path,*raw,sha,0));
  std::vector<std::uint8_t> duplicate(raw->begin(),raw->end());
  duplicate.insert(duplicate.end(),raw->begin(),raw->end());
  assert(gtrader::runtime::plugin_sha256_bytes_v1(duplicate,wrong));
  assert(!publish_gro2_packed_genesis_v1(path,duplicate,wrong,4));
  assert(!std::filesystem::exists(path.parent_path()));
  const auto retired=publish_gro2_packed_genesis_v1(path,*raw,sha,4);
  assert(retired && !publish_gro2_packed_genesis_v1(path,*raw,sha,4));
  const auto& snapshot=retired->snapshot;
  assert(snapshot.archive.source.byte_cut==raw->size());
  assert(verify_gro2_segment_archive_v1(snapshot.archive));
  auto forged=snapshot;
  ++forged.archive.packed_bytes;
  assert(!recover_gro2_writer_retirement_v1(forged));
  forged=snapshot;
  forged.archive.source.sha256[0]^=1;
  assert(!recover_gro2_writer_retirement_v1(forged));
  {
    Gro2WalV1 wal(*retired,Gro2WalOpenModeV1::CreateNew);
    assert(wal.healthy() && !acquire_gro2_split_writer_v1(*retired));
    auto changed=ready;
    ++changed.fields[1];
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Replay);
    assert(wal.append_ready(changed)==Gro2ReadyStatusV1::Conflict);
    assert(wal.append_unknown_if_ready(changed)==Gro2UnknownStatusV1::Unavailable);
    const auto copy=snapshot.archive.path/"0.gro2";
    for (const auto& file:{path,copy}) {
      struct stat info{};
      assert(::stat(file.c_str(),&info)==0 && info.st_size>1);
      archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
      archive_reads->error_offset=info.st_size-1;
      auto untouched=changed;
      assert(wal.read_plan(ready.fields[0],untouched)==Gro2PlanStatusV1::Unavailable &&
             untouched.fields==changed.fields);
      assert(archive_reads->bytes==static_cast<std::size_t>(info.st_size-1));
      archive_reads->bytes=0;
      assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Unavailable);
      assert(archive_reads->bytes==static_cast<std::size_t>(info.st_size-1));
      archive_reads->bytes=0;
      assert(wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::Unavailable);
      assert(archive_reads->bytes==static_cast<std::size_t>(info.st_size-1));
      archive_reads.reset();
    }
    const auto swapped=root/"spare";
    std::filesystem::rename(copy,swapped);
    std::filesystem::copy_file(swapped,copy);
    assert(!wal.healthy());
    std::filesystem::remove(copy);
    std::filesystem::rename(swapped,copy);
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    const auto observed=wal.capture_unknown(ready.fields[0]);
    assert(observed && observed->ready_offset==0 && observed->unknown_offset==raw->size());
  }
  Gro2WalV1 reopened(*retired,Gro2WalOpenModeV1::RecoverExisting);
  assert(reopened.healthy() &&
      reopened.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::AlreadyUnknown);
}

// A durable Unknown that loses its physical authority during retention
// must not be acknowledged. Restore the old file and prove cold replay
// still rejects a second Unknown for the same plan.
void verify_packed_retention_fault(const std::filesystem::path& root,
                                   const Gro2RecordV1& ready) {
  const auto frame=encode_gro2(ready);
  assert(frame);
  std::array<std::uint8_t,32> digest{};
  if (!gtrader::runtime::plugin_sha256_bytes_v1(*frame,digest)) return;
  const auto source=root/"retain-fault"/"routes.gro2";
  const auto retired=publish_gro2_packed_genesis_v1(source,*frame,digest,4);
  assert(retired);
  const auto receipt=[&] {
    Gro2WalV1 active(*retired,Gro2WalOpenModeV1::CreateNew);
    return publish_gro2_continuation_cut_store_v1(root/"retain-fault.g2c",active);
  }();
  assert(receipt);
  Gro2ContinuationCutStoreV1 store(*receipt);
  const auto copy=retired->snapshot.archive.path/"0.gro2";
  const auto saved=root/"saved-archive";
  {
    Gro2WalV1 wal(Gro2ContinuationWriterV1{*retired,receipt->initial,
        [&](const Gro2ContinuationCutV1& next) {
          if (!store.retain(next)) return false;
          if (next.active.byte_cut) std::filesystem::rename(copy,saved);
          return true;
        }});
    assert(wal.healthy());
    auto stale=ready;
    ++stale.fields[10];
    assert(wal.append_unknown_if_ready(stale)==Gro2UnknownStatusV1::Unavailable);
    const auto empty=store.latest();
    assert(empty && !empty->active.byte_cut);
    assert(wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::IoError);
    assert(!wal.healthy() && std::filesystem::exists(saved));
    std::filesystem::rename(saved,copy);
    assert(!wal.healthy());
  }
  const auto cut=store.latest();
  assert(cut && cut->active.byte_cut==frame->size());
  Gro2WalV1 recovered(*retired,*cut);
  assert(recovered.healthy() &&
         recovered.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::AlreadyUnknown);
}

// A witnessed manifest must never reopen as an unwitnessed selector. Keep
// the independent receipt and the witness outside the packed source tree.
void verify_storage_witness(const std::filesystem::path& directory,
                            const Gro2RecordV1& ready) {
  const auto frame=encode_gro2(ready);
  assert(frame);
  std::array<std::uint8_t,32> digest{};
  if (!gtrader::runtime::plugin_sha256_bytes_v1(*frame,digest)) return;
  const auto publish=[&](const std::filesystem::path& root,std::size_t capacity=4,bool tip=false) {
    assert(std::filesystem::create_directory(root));
    const auto source=root/"packed"/"source.gro2";
    const auto manifest=source.parent_path()/"generations.g2m";
    const auto witness=root/"independent.g2h";
    const auto retired=publish_gro2_packed_genesis_v1(source,*frame,digest,capacity,witness);
    assert(retired);
    const auto initial=[&] {
      Gro2WalV1 active(*retired,Gro2WalOpenModeV1::CreateNew);
      const auto create=tip ? publish_gro2_witnessed_tip_v1 : publish_gro2_continuation_cut_store_v1;
      return create(gro2_manifest_cut_path_v1(manifest,0),active);
    }();
    assert(initial && initial->initial.active.byte_cut==0);
    assert(!publish_gro2_continuation_manifest_v1(manifest,*retired,*initial));
    assert(!std::filesystem::exists(manifest));
    const auto receipt=publish_gro2_continuation_manifest_v1(
        manifest,*retired,*initial,witness);
    assert(receipt && receipt->witness && receipt->witness->path==witness &&
           std::filesystem::file_size(witness)==232);
    return std::pair{*retired,*receipt};
  };
#if defined(__APPLE__)
  {
    const auto [binding,publication]=publish(directory/"protected-history",2);
    const auto& source=binding.snapshot.source_path;
    const auto& archive=binding.snapshot.archive;
    const auto replica=archive.path/"0.gro2";
    const auto segment=gro2_continuation_path_v1(source,0);
    const auto protected_file=[](const auto& path) {
      struct stat info{};
      assert(::lstat(path.c_str(),&info)==0 && (info.st_flags&UF_IMMUTABLE));
      errno=0;
      assert(::open(path.c_str(),O_WRONLY|O_NONBLOCK|O_CLOEXEC)<0 &&
             (errno==EPERM || errno==EACCES));
      assert(::unlink(path.c_str())<0 && errno==EPERM);
    };
    const auto target=directory/"protected-objects";
    assert(std::filesystem::create_directory(target));
    const auto& prefix=archive.segments.at(0);
    const Gro2PrefixCutV1 physical{prefix.file.device,prefix.file.inode,
                                   archive.packed_bytes,prefix.sha256};
    const auto first=publish_gro2_protected_payload_v1(replica,physical,target/"prefix");
    assert(first && verify_gro2_protected_payload_v1(*first,physical));
    protected_file(first->path);
    assert(!publish_gro2_protected_payload_v1(replica,physical,first->path));
    auto wrong=physical;
    wrong.sha256.back()^=1;
    assert(!verify_gro2_protected_payload_v1(*first,wrong));
    assert(!publish_gro2_protected_payload_v1(replica,wrong,target/"bad"));
    assert(!std::filesystem::exists(target/"bad"));
    {
      Gro2ContinuationManifestV1 manifest(publication,binding);
      std::optional<Gro2ContinuationCutStoreV1> store(publication.initial);
      Gro2ContinuationWriterV1 writer{binding,publication.initial.initial,
          [&](const auto& cut) { return store->retain(cut); }};
      assert(manifest.bind_writer(writer,*store));
      std::optional<Gro2WalV1> wal(std::move(writer));
      auto plan=ready;
      ++plan.fields[0];
      ++plan.fields[10];
      assert(wal->append_ready(plan)==Gro2ReadyStatusV1::Appended &&
             wal->append_unknown_if_ready(plan)==Gro2UnknownStatusV1::Appended);
      const int stale=::open(segment.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
      assert(stale>=0);
      const auto seal=seal_gro2_continuation_v1(*store,*wal);
      assert(seal);
      assert(manifest.recover_rotated_writer(store,wal,{},{},&*seal));
      assert(wal->capture_unknown(plan.fields[0]));
      const auto selected=manifest.latest();
      assert(selected && selected->chain.sealed.size()==1);
      const auto& cut=selected->chain.sealed.front().cut.active;
      const auto copy=publish_gro2_protected_payload_v1(segment,cut,target/"seal-0");
      assert(copy && copy->installed.st_ino!=cut.inode);
      protected_file(copy->path);
      const auto child=::fork();
      assert(child>=0);
      if (!child) ::_exit(verify_gro2_protected_payload_v1(*copy,cut) ? 0 : 1);
      int status{};
      assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
      // An old descriptor can mutate its original inode, never the new one.
      std::uint8_t byte{};
      assert(::pread(stale,&byte,1,0)==1);
      byte^=1;
      assert(::pwrite(stale,&byte,1,0)==1 && ::fsync(stale)==0 && ::close(stale)==0);
      assert(!wal->healthy() && verify_gro2_protected_payload_v1(*copy,cut));
      assert(!publish_gro2_protected_payload_v1(segment,cut,target/"corrupt"));
      assert(::chflags(copy->path.c_str(),0)==0);
      assert(!verify_gro2_protected_payload_v1(*copy,cut));
    }
    assert(::chflags(first->path.c_str(),0)==0);
  }
#endif
  const auto [retired,receipt]=publish(directory/"witness-rollback");
  const auto& witness=receipt.witness->path;
  const auto& initial=receipt.initial;
  const auto active=gro2_continuation_path_v1(retired.snapshot.source_path,0);
  const auto empty_store_size=std::filesystem::file_size(initial.path);
  const auto rejected=[&](const Gro2ContinuationManifestReceiptV1& candidate) {
    Gro2ContinuationManifestV1 opened(candidate,retired);
    assert(!opened.latest());
  };
  {
    auto forged=receipt;
    forged.witness.reset();
    rejected(forged);
    forged=receipt;
    ++forged.witness->file.inode;
    rejected(forged);
    // Matching a copied witness to its new inode must not rebind the manifest.
    forged=receipt;
    forged.witness->path=directory/"copied.g2h";
    assert(std::filesystem::copy_file(witness,forged.witness->path));
    struct stat copy{};
    assert(::stat(forged.witness->path.c_str(),&copy)==0);
    forged.witness->file.device=static_cast<std::uint64_t>(copy.st_dev);
    forged.witness->file.inode=static_cast<std::uint64_t>(copy.st_ino);
    rejected(forged);
  }
  {
    auto forged=retired;
    forged.snapshot.witness_path.clear();
    assert(!recover_gro2_writer_retirement_v1(forged.snapshot));
    Gro2WalV1 reader(retired,initial.initial);
    assert(reader.healthy() &&
           reader.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::Unavailable);
  }
  {
    Gro2ContinuationCutStoreV1 store(initial);
    Gro2WalV1 unbound(Gro2ContinuationWriterV1{retired,initial.initial,
        [&](const auto& cut) { return store.retain(cut); }});
    assert(!unbound.healthy() && !std::filesystem::file_size(active));
  }
  auto next=ready;
  ++next.fields[0];
  ++next.fields[10];
  // G2C2 stores only the current frontier. A local head never grants
  // admission without the exact G2M2 selection, WAL length and witness.
  for (int phase=0;phase<3;++phase) {
    const auto [history,selection]=publish(directory/("tip-"+std::to_string(phase)),4,true);
    const auto& head=selection.initial;
    const auto image=[&] {
      std::array<unsigned char,120> data{};
      const int fd=::open(head.path.c_str(),O_RDONLY|O_CLOEXEC);
      assert(fd>=0 && ::pread(fd,data.data(),data.size(),0)==120 && ::close(fd)==0);
      assert(std::filesystem::file_size(head.path)==120 && data[3]=='2');
      return data;
    };
    const auto empty=image();
    {
      auto legacy=selection;
      legacy.initial.witnessed_tip=false;
      assert(!Gro2ContinuationManifestV1(legacy,history).latest());
      assert(!Gro2ContinuationCutStoreV1(legacy.initial).latest());
      Gro2ContinuationCutStoreV1 standalone(head);
      assert(standalone.latest() && !standalone.retain(head.initial));
    }
    const auto child=::fork();
    assert(child>=0);
    if (!child) {
      Gro2ContinuationManifestV1 manifest(selection,history);
      Gro2ContinuationCutStoreV1 store(head);
      auto crash=[] { ::kill(::getpid(),SIGKILL); ::_exit(2); };
      Gro2ContinuationWriterV1 writer{history,head.initial,[&](const auto& cut) {
        if (!cut.active.byte_cut) return store.retain(cut);
        if (phase==0) crash(); // WAL synced, head unchanged
        if (!store.retain(cut)) return false;
        if (phase==1) crash(); // head synced, witness unchanged
        return true;
      }};
      assert(manifest.bind_writer(writer,store));
      Gro2WalV1 wal(std::move(writer));
      assert(wal.append_ready(next)==Gro2ReadyStatusV1::Appended &&
             wal.append_unknown_if_ready(next)==Gro2UnknownStatusV1::Appended);
      crash();
    }
    int status{};
    assert(::waitpid(child,&status,0)==child && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
    assert((image()==empty)==(phase==0));
    if (phase<2) {
      assert(!Gro2ContinuationManifestV1(selection,history).latest());
      continue;
    }
    {
      Gro2ContinuationManifestV1 manifest(selection,history);
      Gro2ContinuationCutStoreV1 store(head);
      const auto tip=store.latest();
      assert(tip && manifest.witness_matches(*tip));
      Gro2ContinuationWriterV1 writer{history,*tip,[&](const auto& cut) { return store.retain(cut); }};
      assert(manifest.bind_writer(writer,store));
      Gro2WalV1 wal(std::move(writer));
      assert(wal.healthy() && wal.capture_unknown(next.fields[0]));
      assert(wal.append_unknown_if_ready(next)!=Gro2UnknownStatusV1::Appended);
    }
    const auto committed=image();
    const int fd=::open(head.path.c_str(),O_WRONLY|O_CLOEXEC);
    assert(fd>=0);
    for (const auto n:{1,55,56,88,119,120}) {
      // Simulate a torn image at field boundaries or a valid old head.
      assert(::pwrite(fd,committed.data(),120,0)==120 &&
             ::pwrite(fd,empty.data(),n,0)==n && ::fsync(fd)==0);
      if (image()!=committed) assert(!Gro2ContinuationManifestV1(selection,history).latest());
    }
    assert(::ftruncate(fd,119)==0 && ::fsync(fd)==0 && ::close(fd)==0);
    assert(!Gro2ContinuationManifestV1(selection,history).latest());
  }
  // Isolate the raw WAL contribution to a witnessed Ready + Claim. Each
  // trial owns its files: a post-sync failure can leave an unselected tail.
  for (bool claim:{false,true}) for (unsigned fault=0;fault<=3;++fault) {
    const auto root=directory/((claim ? "claim-scan-" : "ready-scan-")+std::to_string(fault));
    const auto [history,selection]=publish(root);
    Gro2ContinuationManifestV1 manifest(selection,history);
    assert(manifest.latest());
    Gro2ContinuationCutStoreV1 store(selection.initial);
    std::size_t retains{};
    Gro2ContinuationWriterV1 writer{history,selection.initial.initial,[&](const auto& cut) {
      ++retains;
      return store.retain(cut);
    }};
    assert(manifest.bind_writer(writer,store));
    Gro2WalV1 wal(std::move(writer));
    if (claim) assert(wal.append_ready(next)==Gro2ReadyStatusV1::Appended);
    const auto before=store.latest();
    assert(before && manifest.witness_matches(*before));
    const auto baseline=retains;
    const auto& source=history.snapshot.source_path;
    struct stat st{};
    assert(::stat(source.c_str(),&st)==0 && st.st_size>0);
    const auto length=static_cast<std::size_t>(st.st_size);
    archive_reads=ArchiveReadProbe{st.st_dev,st.st_ino,0};
    archive_reads->source_fault_pass=fault;
    const auto start=std::chrono::steady_clock::now();
    if (claim) {
      const auto result=wal.append_unknown_if_ready(next);
      assert(result==(!fault ? Gro2UnknownStatusV1::Appended :
          fault==1 ? Gro2UnknownStatusV1::Unavailable : Gro2UnknownStatusV1::IoError));
    } else {
      const auto result=wal.append_ready(next);
      assert(result==(!fault ? Gro2ReadyStatusV1::Appended :
          fault==1 ? Gro2ReadyStatusV1::Unavailable : Gro2ReadyStatusV1::IoError));
    }
    const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-start).count();
    const auto probe=*archive_reads;
    archive_reads.reset();
    const auto after=store.latest();
    const auto size=std::filesystem::file_size(gro2_continuation_path_v1(source,0));
    std::fprintf(stderr,"wal-scan op=%s fault=%u visits=%zu calls=%zu bytes=%zu ns=%lld "
        "before=%llu physical=%llu retained=%llu callbacks=%zu\n",claim ? "claim" : "ready",
        fault,probe.bytes/length,probe.calls,probe.bytes,static_cast<long long>(ns),
        static_cast<unsigned long long>(before->active.byte_cut),
        static_cast<unsigned long long>(size),
        static_cast<unsigned long long>(after ? after->active.byte_cut : 0),retains-baseline);
    assert(probe.bytes/length==(fault ? fault : 3) && probe.bytes%length==0);
    const bool retained=!fault || fault==3;
    assert(after && retains==baseline+retained &&
           after->active.byte_cut==before->active.byte_cut+retained*frame->size());
    assert(size==before->active.byte_cut+(fault!=1)*frame->size());
    if (fault>=2) {
      assert(wal.status()==Gro2WalStatusV1::IoError);
      assert(wal.append_ready(next)==Gro2ReadyStatusV1::Unavailable &&
             wal.append_unknown_if_ready(next)==Gro2UnknownStatusV1::Unavailable);
      assert(retains==baseline+retained);
    }
  }
  std::uintmax_t ready_store_size{};
  {
    Gro2ContinuationManifestV1 manifest(receipt,retired);
    assert(manifest.latest());
    Gro2ContinuationCutStoreV1 store(initial);
    const auto first=store.latest();
    assert(first && manifest.witness_matches(*first));
    std::size_t retains{};
    Gro2ContinuationWriterV1 writer{retired,*first,[&](const auto& cut) {
      ++retains;
      return store.retain(cut);
    }};
    assert(manifest.bind_writer(writer,store));
    Gro2WalV1 wal(std::move(writer));
    assert(wal.healthy() && wal.plan_status(ready.fields[0])==Gro2PlanStatusV1::Ready);
    const auto baseline=retains;
    const auto unchanged=[&] {
      const auto still_empty=store.latest();
      assert(still_empty && !still_empty->active.byte_cut && retains==baseline &&
             !std::filesystem::file_size(active) &&
             std::filesystem::file_size(initial.path)==empty_store_size);
    };
    const auto denied=[&] {
      assert(wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::Unavailable);
      assert(wal.append_ready(next)==Gro2ReadyStatusV1::Unavailable);
      assert(!manifest.witness_matches(*first));
      unchanged();
    };
    const auto child=::fork();
    assert(child>=0);
    if (!child) {
      ::_exit(!manifest.latest() && !manifest.witness_matches(*first) &&
          wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::Unavailable ? 0 : 2);
    }
    int result{};
    assert(::waitpid(child,&result,0)==child && WIFEXITED(result) && !WEXITSTATUS(result));
    unchanged();

    struct stat info{};
    const int fd=::open(witness.c_str(),O_RDWR|O_CLOEXEC);
    std::uint8_t saved{};
    assert(fd>=0 && ::fstat(fd,&info)==0 && info.st_size==232 &&
           ::pread(fd,&saved,1,16)==1);
    const auto altered=static_cast<std::uint8_t>(saved^1U);
    assert(::pwrite(fd,&altered,1,16)==1 && ::fsync(fd)==0);
    denied();
    assert(::pwrite(fd,&saved,1,16)==1 && ::fsync(fd)==0 && ::close(fd)==0);
    assert(manifest.witness_matches(*first) && wal.healthy());

    const auto moved=directory/"moved.g2h";
    std::filesystem::rename(witness,moved);
    denied();
    assert(std::filesystem::copy_file(moved,witness));
    denied();
    std::filesystem::rename(moved,witness);
    assert(manifest.witness_matches(*first) && wal.healthy());

    archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
    archive_reads->error_offset=info.st_size-1;
    assert(wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::Unavailable);
    assert(archive_reads->bytes==static_cast<std::size_t>(info.st_size-1));
    archive_reads.reset();
    unchanged();
    assert(manifest.witness_matches(*first) && wal.healthy());
    assert(wal.append_ready(next)==Gro2ReadyStatusV1::Appended);
    const auto pending=store.latest();
    assert(pending && pending->active.byte_cut==frame->size() &&
           manifest.witness_matches(*pending) && !manifest.witness_matches(*first));
    ready_store_size=std::filesystem::file_size(initial.path);
    assert(ready_store_size>empty_store_size);
    assert(wal.append_unknown_if_ready(next)==Gro2UnknownStatusV1::Appended);
    const auto committed=store.latest();
    assert(committed && committed->active.byte_cut==2*frame->size() &&
           manifest.witness_matches(*committed) && !manifest.witness_matches(*pending));
  }
  {
    Gro2ContinuationManifestV1 manifest(receipt,retired);
    assert(manifest.latest());
    Gro2ContinuationCutStoreV1 store(initial);
    const auto committed=store.latest();
    assert(committed && manifest.witness_matches(*committed));
    Gro2ContinuationWriterV1 writer{retired,*committed,
        [&](const auto& cut) { return store.retain(cut); }};
    assert(manifest.bind_writer(writer,store));
    Gro2WalV1 wal(std::move(writer));
    assert(wal.append_unknown_if_ready(next)==Gro2UnknownStatusV1::AlreadyUnknown &&
           wal.plan_status(ready.fields[0])==Gro2PlanStatusV1::Ready);
  }

  // Remove exactly the Unknown and its retained cut. Both old prefixes
  // remain valid on their original inodes. Only the witness is ahead.
  const auto rewind=[](const std::filesystem::path& path,std::uintmax_t length) {
    const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
    struct stat before{},after{};
    assert(fd>=0 && ::fstat(fd,&before)==0 && before.st_size>static_cast<off_t>(length) &&
           ::ftruncate(fd,static_cast<off_t>(length))==0 && ::fsync(fd)==0 &&
           ::stat(path.c_str(),&after)==0 && before.st_dev==after.st_dev &&
           before.st_ino==after.st_ino && after.st_size==static_cast<off_t>(length) &&
           ::close(fd)==0);
  };
  rewind(active,frame->size());
  rewind(initial.path,ready_store_size);
  {
    Gro2ContinuationCutStoreV1 store(initial);
    const auto prior=store.latest();
    assert(prior && prior->active.byte_cut==frame->size());
  }
  rejected(receipt);

  // A retired writer's proof must not survive a live index transfer.
  // The successor must retain and verify the independent witness too.
  const auto [rotation,selector]=publish(directory/"witness-rotation");
  auto pending=next;
  ++pending.fields[0];
  ++pending.fields[10];
  std::vector<char> old_image;
  {
    Gro2ContinuationManifestV1 manifest(selector,rotation);
    assert(manifest.latest());
    std::optional<Gro2ContinuationCutStoreV1> store(selector.initial);
    std::optional<Gro2WalV1> wal;
    Gro2ContinuationWriterV1 writer{rotation,selector.initial.initial,
        [&](const auto& cut) { return store->retain(cut); }};
    assert(manifest.bind_writer(writer,*store));
    wal.emplace(std::move(writer));
    assert(wal->append_unknown_if_ready(ready)==Gro2UnknownStatusV1::Appended);
    assert(wal->append_ready(next)==Gro2ReadyStatusV1::Appended);
    assert(wal->append_unknown_if_ready(next)==Gro2UnknownStatusV1::Appended);
    assert(wal->append_ready(pending)==Gro2ReadyStatusV1::Appended);
    const auto full=store->latest();
    assert(full && manifest.witness_matches(*full));
    {
      std::ifstream file(selector.witness->path,std::ios::binary);
      old_image.assign(std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>{});
      assert(!old_image.empty());
    }
    struct stat source_info{};
    assert(::stat(rotation.snapshot.source_path.c_str(),&source_info)==0 && source_info.st_size>0);
    const auto measure=[&](const char* phase,auto action) {
      archive_reads=ArchiveReadProbe{source_info.st_dev,source_info.st_ino,0};
      archive_reads->source_fault_pass=0;
      const auto start=std::chrono::steady_clock::now();
      auto result=action();
      const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now()-start).count();
      const auto probe=*archive_reads;
      archive_reads.reset();
      const auto length=static_cast<std::size_t>(source_info.st_size);
      assert(result && probe.bytes && probe.bytes%length==0);
      std::fprintf(stderr,"wal-scan op=%s calls=%zu bytes=%zu source_equivalents=%zu ns=%lld\n",
          phase,probe.calls,probe.bytes,probe.bytes/length,static_cast<long long>(ns));
      return result;
    };
    const auto seal=measure("seal",[&] { return seal_gro2_continuation_v1(*store,*wal); });
    assert(measure("recover",[&] { return manifest.recover_rotated_writer(store,wal,{},{},&*seal); }));
    const auto empty=store->latest();
    assert(empty && !empty->active.byte_cut && manifest.witness_matches(*empty) &&
           !manifest.witness_matches(*full));
    struct stat info{};
    assert(::stat(selector.witness->path.c_str(),&info)==0 && info.st_size>0);
    archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
    archive_reads->error_offset=info.st_size-1;
    assert(wal->append_unknown_if_ready(pending)==Gro2UnknownStatusV1::Unavailable);
    assert(archive_reads->bytes==static_cast<std::size_t>(info.st_size-1));
    archive_reads.reset();
    assert(manifest.witness_matches(*empty));
    assert(wal->append_unknown_if_ready(pending)==Gro2UnknownStatusV1::Appended);
    const auto advanced=store->latest();
    assert(advanced && advanced->active.byte_cut==frame->size() &&
           manifest.witness_matches(*advanced));
  }
  {
    Gro2ContinuationManifestV1 manifest(selector,rotation);
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.size()==1);
    Gro2ContinuationCutStoreV1 store(selected->store);
    const auto advanced=store.latest();
    assert(advanced && manifest.witness_matches(*advanced));
    Gro2WalV1 recovered(selected->chain,*advanced);
    assert(recovered.plan_status(pending.fields[0])==Gro2PlanStatusV1::Unknown);
  }
  {
    // Replay an intact witness from the previous generation in place.
    std::ofstream file(selector.witness->path,std::ios::binary|std::ios::trunc);
    file.write(old_image.data(),static_cast<std::streamsize>(old_image.size()));
    file.close();
    assert(file);
    Gro2ContinuationManifestV1 stale(selector,rotation);
    assert(!stale.latest());
  }

  // A successful callback alone cannot authorize publication. Independently
  // verify the selected store and manifest, and latch ambiguous outcomes.
  for (int failure=0;failure<6;++failure) {
    const auto root=directory/("witness-callback-"+std::to_string(failure));
    const auto [binding,selection]=publish(root);
    const auto& selected=selection.initial;
    const auto target=failure==0 ? selection.path :
        failure==1 ? selected.path : selection.witness->path;
    const auto moved=root/"replaced";
    {
      Gro2ContinuationManifestV1 manifest(selection,binding);
      Gro2ContinuationCutStoreV1 store(selected);
      Gro2ContinuationWriterV1 writer{binding,selected.initial,
          [&](const auto& cut) {
            if (!store.retain(cut)) return false;
            if (!cut.active.byte_cut) return true;
            if (failure==3) return false;
            if (failure==4) throw std::runtime_error("injected retention failure");
            if (failure==5) return true;
            std::filesystem::rename(target,moved);
            return true;
          }};
      assert(manifest.bind_writer(writer,store));
      Gro2WalV1 wal(std::move(writer));
      SealSyncProbe sync;
      if (failure==5) {
        sync.fail_at=3; // frame, retained cut, independent witness
        seal_sync=&sync;
      }
      assert(wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::IoError);
      seal_sync=nullptr;
      if (failure==5) {
        assert(sync.calls==3 && static_cast<std::uint64_t>(sync.files[2].st_ino)==
               selection.witness->file.inode);
      }
      if (failure<3) std::filesystem::rename(moved,target);
      assert(!manifest.latest() && !manifest.witness_matches(selected.initial));
      assert(!wal.healthy() && wal.append_unknown_if_ready(ready)==
             Gro2UnknownStatusV1::Unavailable);
    }
    Gro2ContinuationManifestV1 replay(selection,binding);
    if (failure!=5) {
      assert(!replay.latest());
    } else {
      // The sync result was uncertain. Only complete cold recovery can
      // resync the exact image and find the already durable Unknown.
      const auto state=replay.latest();
      assert(state);
      Gro2ContinuationCutStoreV1 store(state->store);
      const auto latest=store.latest();
      assert(latest && replay.witness_matches(*latest));
      Gro2WalV1 audit(state->chain,*latest);
      assert(audit.plan_status(ready.fields[0])==Gro2PlanStatusV1::Unknown);
    }
  }

  // The manifest and store leases must survive for the entire writer.
  for (bool release_manifest:{false,true}) {
    const auto [binding,selection]=publish(directory/(release_manifest ?
        "witness-manifest-lifetime" : "witness-store-lifetime"));
    std::optional<Gro2ContinuationManifestV1> manifest;
    manifest.emplace(selection,binding);
    std::optional<Gro2ContinuationCutStoreV1> store(selection.initial);
    Gro2ContinuationWriterV1 writer{binding,selection.initial.initial,
        [&](const auto& cut) { return store && store->retain(cut); }};
    assert(manifest->bind_writer(writer,*store));
    Gro2WalV1 wal(std::move(writer));
    if (release_manifest) manifest.reset();
    else {
      store.reset();
      store.emplace(selection.initial);
      Gro2ContinuationWriterV1 another{binding,selection.initial.initial,
          [&](const auto& cut) { return store->retain(cut); }};
      assert(!manifest->bind_writer(another,*store));
    }
    assert(!wal.healthy() && !wal.capture_unknown(ready.fields[0]));
    assert(wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::Unavailable);
    assert(std::filesystem::file_size(gro2_continuation_path_v1(
        binding.snapshot.source_path,0))==0);
  }

  // The external frame sync can destroy the store before the retain callback.
  {
    const auto [binding,selection]=publish(directory/"witness-sync-release");
    Gro2ContinuationManifestV1 manifest(selection,binding);
    std::optional<Gro2ContinuationCutStoreV1> store(selection.initial);
    std::size_t calls{};
    Gro2ContinuationWriterV1 writer{binding,selection.initial.initial,
        [&](const auto& cut) {
          ++calls;
          return store && store->retain(cut);
        }};
    assert(manifest.bind_writer(writer,*store));
    Gro2WalV1 wal(std::move(writer),[&](int fd) {
      store.reset();
      return ::fsync(fd);
    });
    assert(wal.healthy() && calls==1);
    assert(wal.append_unknown_if_ready(ready)==Gro2UnknownStatusV1::IoError &&
           calls==1 && !wal.healthy() && !manifest.latest());
  }

  constexpr auto thread_block=64*Gro2FrameV1{}.size();
  // Damage only the bytes returned by pread. The inode, timestamps and
  // retained image remain intact, so only a fresh comparison can catch it.
  const auto check_history=[&](Gro2WalV1& wal,const Gro2RecordV1& record,
                               std::size_t length,std::size_t block) {
    assert(length>block+1);
    auto& probe=*archive_reads;
    auto sentinel=record;
    sentinel.kind=Gro2KindV1::Unknown;
    sentinel.fields[0]=0;
    auto observed=sentinel;
    const auto withheld=[&] {
      probe.bytes=0;
      assert(wal.read_plan(record.fields[0],observed)==Gro2PlanStatusV1::Unavailable &&
             observed.kind==sentinel.kind && observed.fields==sentinel.fields);
    };
    probe.error_offset=length-1;
    withheld();
    assert(probe.bytes==length-1);
    probe.bytes=0;
    assert(wal.append_unknown_if_ready(record)==Gro2UnknownStatusV1::Unavailable &&
           probe.bytes==length-1);
    probe.error_offset.reset();
    for (const auto offset:{block-1,block,length-1}) {
      probe.corrupt_offset=offset;
      withheld();
      assert(probe.bytes>offset);
    }
    assert(wal.append_unknown_if_ready(record)==Gro2UnknownStatusV1::Unavailable);
    probe.corrupt_offset.reset();
    probe.bytes=probe.calls=probe.max_read=0;
    assert(wal.read_plan(record.fields[0],observed)==Gro2PlanStatusV1::Ready &&
           observed.kind==record.kind && observed.fields==record.fields &&
           probe.bytes==length && probe.largest_request<=block &&
           probe.calls==(length+block-1)/block);
  };

  // Large irregular data forces complete multi-block source and replica reads.
  {
    const auto root=directory/"witness-large";
    assert(std::filesystem::create_directory(root));
    const auto source=root/"packed"/"source.gro2";
    const auto marker=root/"independent.g2h";
    const auto selector=source.parent_path()/"manifest.g2m";
    std::vector<std::uint8_t> frames;
    auto record=ready;
    std::uint64_t random=11;
    for (std::size_t i=0;i<12000;++i) {
      record.fields[0]=record.fields[10]=i+1;
      for (auto field:{1,2,3,4,5,13,14,15,16,17,24,25}) {
        random^=random<<13;
        random^=random>>7;
        random^=random<<17;
        record.fields[field]=random;
      }
      const auto raw=encode_gro2(record);
      assert(raw);
      frames.insert(frames.end(),raw->begin(),raw->end());
    }
    std::array<std::uint8_t,32> sha{};
    assert(gtrader::runtime::plugin_sha256_bytes_v1(frames,sha));
    const auto binding=publish_gro2_packed_genesis_v1(source,frames,sha,4,marker);
    assert(binding && binding->snapshot.archive.packed_bytes>1024*1024);
    const auto first=[&] {
      // A large logical prefix with 12 irregular columns. Neither archive
      // verification nor cold recovery may allocate the whole decoded image.
      std::size_t largest{};
      largest_cold_allocation=&largest;
      assert(verify_gro2_segment_archive_v1(binding->snapshot.archive));
      Gro2WalV1 active(*binding,Gro2WalOpenModeV1::CreateNew);
      largest_cold_allocation=nullptr;
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
      assert(largest>=binding->snapshot.archive.packed_bytes && largest<frames.size());
#endif
      assert(active.healthy());
      return publish_gro2_continuation_cut_store_v1(
          gro2_manifest_cut_path_v1(selector,0),active);
    }();
    assert(first);
    const auto published=publish_gro2_continuation_manifest_v1(
        selector,*binding,*first,marker);
    assert(published);
    Gro2ContinuationManifestV1 manifest(*published,*binding);
    Gro2ContinuationCutStoreV1 store(*first);
    Gro2ContinuationWriterV1 writer{*binding,first->initial,
        [&](const auto& cut) { return store.retain(cut); }};
    assert(manifest.bind_writer(writer,store));
    Gro2WalV1 wal(std::move(writer));
    constexpr auto worker_bytes=Gro2VerificationWorkspaceV1::capacity;
    static_assert(worker_bytes==512*Gro2FrameV1{}.size());
    {
      // The catalog and replica must use the same worker block. The
      // expected catalog stays independent even on short/interrupted reads.
      Gro2VerificationWorkspaceV1 workspace;
      const auto& archive=binding->snapshot.archive;
      struct stat info{};
      assert(::stat((archive.path/"0.gro2").c_str(),&info)==0);
      archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
      assert(wal.healthy() && archive_reads->largest_request==worker_bytes);
      const auto* buffer=archive_reads->largest_buffer;
      assert(::stat((archive.path/"catalog.g2a").c_str(),&info)==0 && info.st_size==136);
      archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
      archive_reads->max_read=7;
      archive_reads->interrupt_next=true;
      assert(wal.healthy() && archive_reads->interrupts==1 &&
             archive_reads->bytes==136 && archive_reads->largest_buffer==buffer);
      archive_reads->corrupt_offset=135;
      Gro2RecordV1 observed;
      assert(wal.read_plan(record.fields[0],observed)==Gro2PlanStatusV1::Unavailable);
      archive_reads->corrupt_offset.reset();
      archive_reads->error_offset=135;
      assert(wal.append_unknown_if_ready(record)==Gro2UnknownStatusV1::Unavailable);
      archive_reads.reset();
      assert(wal.healthy());
    }
    for (const auto& path:{source,binding->snapshot.archive.path/"0.gro2"}) {
      struct stat info{};
      assert(::stat(path.c_str(),&info)==0);
      const auto length=static_cast<std::size_t>(info.st_size);
      archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
      archive_reads->max_read=8191;
      archive_reads->interrupt_next=true;
      assert(wal.healthy() && archive_reads->interrupts==1 &&
             archive_reads->bytes==length && archive_reads->calls>128);
      assert(archive_reads->largest_request<=thread_block);
      check_history(wal,record,length,thread_block);
      // Both workers use the same scope. Corruption of either file must
      // still veto the operation, including across a worker block boundary.
      const auto observe=[&](std::size_t block) {
        archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
        assert(wal.healthy() && archive_reads->bytes==length &&
               archive_reads->largest_request==block);
        return archive_reads->largest_buffer;
      };
      {
        Gro2VerificationWorkspaceV1 workspace;
        const auto* outer=observe(worker_bytes);
        assert(outer);
        // A failed inner allocation must leave the outer TLS binding intact.
        allocations_before_rejection=0;
        reject_next_allocation=true;
        try {
          Gro2VerificationWorkspaceV1 rejected;
          assert(false);
        } catch (const std::bad_alloc&) {
          assert(!reject_next_allocation && observe(worker_bytes)==outer);
        }
        {
          Gro2VerificationWorkspaceV1 nested;
          assert(observe(worker_bytes)!=outer);
        }
        assert(observe(worker_bytes)==outer);
        archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
        archive_reads->max_read=8191;
        archive_reads->interrupt_next=true;
        assert(wal.healthy() && archive_reads->interrupts==1 &&
               archive_reads->bytes==length && archive_reads->largest_buffer==outer);
        check_history(wal,record,length,worker_bytes);
        assert(archive_reads->largest_request==worker_bytes &&
               archive_reads->largest_buffer==outer);
      }
      observe(thread_block);
      archive_reads.reset();
      assert(manifest.witness_matches(first->initial) && wal.healthy());
    }
    assert(wal.append_unknown_if_ready(record)==Gro2UnknownStatusV1::Appended &&
           wal.append_unknown_if_ready(record)==Gro2UnknownStatusV1::AlreadyUnknown);
  }

  // Check both sides of marker sync and the new writer's preflight and replay.
  // Damage only a returned byte in each pass. The disk and timestamps stay
  // correct, so a stale observation would incorrectly authorize a successor.
  // The locked source participates in three rounds. Replay uses the replica.
  for (const auto target:{0U,1U,2U,3U}) for (const auto pass:{0U,1U,2U,3U,4U}) {
    // Pass zero interrupts the new seal read, then fails its final byte.
    if ((!pass && target!=1) || (target==3 && pass==4)) continue;
    const auto [binding,published]=publish(directory/("handoff-tail-"+std::to_string(target)+"-"+std::to_string(pass)),2);
    Gro2ContinuationManifestV1 manifest(published,binding);
    std::optional<Gro2ContinuationCutStoreV1> store(published.initial);
    Gro2ContinuationWriterV1 writer{binding,published.initial.initial,
        [&](const auto& cut) { return store->retain(cut); }};
    assert(manifest.bind_writer(writer,*store));
    std::optional<Gro2WalV1> wal(std::move(writer));
    for (std::size_t n=0;n<2;++n) {
      auto plan=ready;
      plan.fields[0]+=1+n;
      plan.fields[10]+=1+n;
      assert(wal->append_ready(plan)==Gro2ReadyStatusV1::Appended &&
             wal->append_unknown_if_ready(plan)==Gro2UnknownStatusV1::Appended);
      const auto seal=seal_gro2_continuation_v1(*store,*wal);
      assert(seal);
      if (!n) {
        assert(manifest.recover_rotated_writer(store,wal,{},{},&*seal));
        assert(wal->append_ready(plan)==Gro2ReadyStatusV1::AlreadyUnknown);
        ++plan.fields[0];
        assert(wal->append_ready(plan)==Gro2ReadyStatusV1::Conflict);
        continue;
      }
      const auto& snapshot=binding.snapshot;
      const auto path=target<2 ? gro2_continuation_path_v1(snapshot.source_path,target) :
          target==2 ? snapshot.archive.path/"0.gro2" : snapshot.source_path;
      const auto length=std::filesystem::file_size(path);
      assert(length>0);
      const auto inject=[&](std::size_t successor) {
        assert(successor==2 && !wal && !store);
        struct stat old{};
        assert(::stat(path.c_str(),&old)==0);
        archive_reads=ArchiveReadProbe{old.st_dev,old.st_ino,0};
        if (pass) archive_reads->source_fault_pass=pass;
        else {
          archive_reads->interrupt_next=true;
          archive_reads->max_read=101;
          archive_reads->error_offset=length-1;
        }
        return true;
      };
      assert(!manifest.recover_rotated_writer(store,wal,{},inject,&*seal));
      assert(!wal && !store && archive_reads);
      if (pass) assert(archive_reads->bytes==pass*length);
      else assert(archive_reads->interrupts==1 && archive_reads->bytes==length-1);
      archive_reads.reset();
      const auto selected=manifest.latest();
      assert(selected && selected->chain.sealed.size()==1 && manifest.witness_matches(seal->cut));
    }
  }

  // A later seal can veto an already extracted plan in the first seal.
  // Conversely a plan in the second seal still requires the entire first.
  {
    constexpr std::size_t capacity=66;
    const auto [binding,published]=publish(directory/"witness-blocks",capacity);
    Gro2ContinuationManifestV1 manifest(published,binding);
    std::optional<Gro2ContinuationCutStoreV1> store(published.initial);
    std::optional<Gro2WalV1> wal;
    Gro2ContinuationWriterV1 writer{binding,published.initial.initial,
        [&](const auto& cut) { return store->retain(cut); }};
    assert(manifest.bind_writer(writer,*store));
    wal.emplace(std::move(writer));
    const auto plan=[&](std::size_t index) {
      auto record=ready;
      record.fields[0]+=index+1;
      record.fields[10]+=index+1;
      return record;
    };
    for (std::size_t generation=0;generation<2;++generation) {
      for (std::size_t i=0;i<capacity;++i)
        assert(wal->append_ready(plan(generation*capacity+i))==Gro2ReadyStatusV1::Appended);
      const auto seal=seal_gro2_continuation_v1(*store,*wal);
      if (generation==1) {
        struct stat first{};
        const auto path=gro2_continuation_path_v1(binding.snapshot.source_path,0);
        assert(::stat(path.c_str(),&first)==0);
        archive_reads=ArchiveReadProbe{first.st_dev,first.st_ino,0};
      }
      assert(seal && manifest.recover_rotated_writer(store,wal,{},{},&*seal));
      if (generation==1) {
        // Each full comparison takes two reads (66 frames / 64-frame block).
        // Prior seals use exact comparisons throughout the handoff.
        std::fprintf(stderr,"previous seal reads: %zu bytes, %zu calls\n",
                     archive_reads->bytes,archive_reads->calls);
        assert(archive_reads->bytes==16*capacity*Gro2FrameV1{}.size() && archive_reads->calls==32);
        archive_reads.reset();
      }
    }
    for (std::size_t generation=0;generation<2;++generation) {
      const auto path=gro2_continuation_path_v1(binding.snapshot.source_path,generation);
      struct stat info{};
      assert(::stat(path.c_str(),&info)==0);
      constexpr auto length=capacity*Gro2FrameV1{}.size();
      assert(static_cast<std::size_t>(info.st_size)==length);
      archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
      archive_reads->max_read=8191;
      archive_reads->interrupt_next=true;
      for (std::size_t i=63;i<capacity;++i) {
        const auto expected=plan(generation*capacity+i);
        Gro2RecordV1 observed;
        archive_reads->bytes=0;
        assert(wal->read_plan(expected.fields[0],observed)==Gro2PlanStatusV1::Ready &&
               observed.fields==expected.fields && archive_reads->bytes==length &&
               archive_reads->interrupts==1 && archive_reads->largest_request<=thread_block);
      }
      const auto other=plan((1-generation)*capacity);
      check_history(*wal,other,length,thread_block);
      {
        // With the larger buffer each generation fits in a single read.
        // A damaged tail must still veto delivery from the other generation.
        Gro2VerificationWorkspaceV1 workspace;
        archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
        archive_reads->corrupt_offset=length-1;
        Gro2RecordV1 observed;
        assert(wal->read_plan(other.fields[0],observed)==Gro2PlanStatusV1::Unavailable &&
               archive_reads->bytes==length && archive_reads->calls==1);
        assert(wal->append_unknown_if_ready(other)==Gro2UnknownStatusV1::Unavailable);
        archive_reads->corrupt_offset.reset();
        assert(wal->read_plan(other.fields[0],observed)==Gro2PlanStatusV1::Ready &&
               observed.fields==other.fields);
      }
      archive_reads.reset();
    }
    const auto empty=store->latest();
    assert(empty && !empty->active.byte_cut && manifest.witness_matches(*empty));
    assert(wal->append_unknown_if_ready(plan(0))==Gro2UnknownStatusV1::Appended &&
           wal->append_unknown_if_ready(plan(0))==Gro2UnknownStatusV1::AlreadyUnknown);
  }

  // Kill the writer after durable retention but before its callback can
  // report success. An older witness cannot authorize the later cut.
  const auto [crash_root,crash_receipt]=publish(directory/"witness-crash");
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    Gro2ContinuationManifestV1 manifest(crash_receipt,crash_root);
    Gro2ContinuationCutStoreV1 store(crash_receipt.initial);
    Gro2ContinuationWriterV1 writer{crash_root,crash_receipt.initial.initial,
        [&](const auto& cut) {
          if (!store.retain(cut)) return false;
          if (cut.active.byte_cut) ::kill(::getpid(),SIGKILL);
          return true;
        }};
    if (!manifest.bind_writer(writer,store)) ::_exit(2);
    Gro2WalV1 wal(std::move(writer));
    (void)wal.append_unknown_if_ready(ready);
    ::_exit(3);
  }
  int result{};
  assert(::waitpid(child,&result,0)==child && WIFSIGNALED(result) &&
         WTERMSIG(result)==SIGKILL);
  {
    Gro2ContinuationCutStoreV1 store(crash_receipt.initial);
    const auto retained=store.latest();
    assert(retained && retained->active.byte_cut==frame->size());
  }
  Gro2ContinuationManifestV1 incomplete(crash_receipt,crash_root);
  assert(!incomplete.latest());
}

// Exercise the persistent rotation path across a real process boundary.
// Keep the last Ready pending when the third full generation is sealed.
void verify_loaded_rotation_crash(const std::filesystem::path& root,
                                  Gro2RecordV1 ready,bool packed,bool parallel=false,bool replica=false) {
  constexpr std::size_t history=4096, capacity=8, rotations=3;
  const auto source=packed ? root/"packed"/"loaded.gro2" : root/"loaded.gro2";
  const auto manifest_path=root/"loaded.g2m";
  const auto plan=[&](std::size_t index) {
    auto record=ready;
    record.fields[0]+=index;
    record.fields[10]+=index;
    if (packed && index==history+1) {
      // First seen after recovery, then carried across two live rotations.
      record.version=2;
      record.fields[46]=31;
    }
    return record;
  };
  {
    std::ofstream seed(root/"loaded.gro2",std::ios::binary);
    for (std::size_t i=0;i<history;++i) {
      const auto item=plan(i);
      Gro2RecordV1 terminal;
      terminal.kind=Gro2KindV1::Unknown;
      terminal.fields[0]=item.fields[0];
      for (const auto& record:{item,terminal}) {
        const auto frame=encode_gro2(record);
        assert(frame);
        seed.write(reinterpret_cast<const char*>(frame->data()),frame->size());
      }
    }
    seed.close();
    assert(seed);
    const int fd=::open((root/"loaded.gro2").c_str(),O_RDWR|O_CLOEXEC);
    assert(fd>=0 && ::fsync(fd)==0 && ::close(fd)==0);
  }
  const auto retired=[&] {
    if (packed) {
      std::ifstream file(root/"loaded.gro2",std::ios::binary);
      std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file),{}};
      const auto last=encode_gro2(plan(history));
      assert(last);
      bytes.insert(bytes.end(),last->begin(),last->end());
      std::array<std::uint8_t,32> digest{};
      assert(gtrader::runtime::plugin_sha256_bytes_v1(bytes,digest));
      return publish_gro2_packed_genesis_v1(source,bytes,digest,capacity);
    }
    Gro2WalV1 original(source,Gro2WalOpenModeV1::RecoverExisting);
    assert(original.append_ready(plan(history))==Gro2ReadyStatusV1::Appended);
    const auto prefix=publish_gro2_prefix_checkpoint_v1(root/"loaded.g2p",original);
    assert(prefix);
    const auto archive=publish_gro2_segment_archive_v1(root/"loaded-archive",128,*prefix,original);
    assert(archive);
    const auto split=publish_gro2_split_snapshot_v1(root/"loaded-tail",*archive,original,capacity);
    assert(split);
    return retire_gro2_writer_v1(*split,original);
  }();
  assert(retired);
  if (packed) {
    // Make the receipt and G2A2 catalog agree on a wrong logical digest.
    // The encoded bytes and their own digest remain valid. Even evidence
    // from the first block must be withheld after staging all 8193 frames.
    auto forged=retired->snapshot;
    forged.archive.source.sha256[0]^=1;
    struct stat catalog{};
    assert(::stat((forged.archive.path/"catalog.g2a").c_str(),&catalog)==0);
    archive_reads=ArchiveReadProbe{catalog.st_dev,catalog.st_ino,0};
    archive_reads->corrupt_offset=56; // magic, packed size, geometry, IDs, cut and count
    assert(!verify_gro2_segment_archive_v1(forged.archive));
    assert(!recover_gro2_split_unknown_v1(forged,plan(0).fields[0]));
    assert(archive_reads->bytes==2*static_cast<std::size_t>(catalog.st_size));
    archive_reads.reset();
    const auto last=recover_gro2_split_unknown_v1(retired->snapshot,plan(history-1).fields[0]);
    assert(last && last->ready_offset==(2*history-2)*Gro2FrameV1{}.size() &&
           last->unknown_offset==(2*history-1)*Gro2FrameV1{}.size());
    assert(!recover_gro2_split_unknown_v1(retired->snapshot,plan(history).fields[0]));
  }
  const auto initial=[&] {
    Gro2WalV1 active(*retired,Gro2WalOpenModeV1::CreateNew);
    return publish_gro2_continuation_cut_store_v1(
        gro2_manifest_cut_path_v1(manifest_path,0),active);
  }();
  assert(initial);
  const auto receipt=publish_gro2_continuation_manifest_v1(manifest_path,*retired,*initial);
  assert(receipt);
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    std::optional<Gro2VerificationWorkspaceV1> lanes;
    if (parallel) lanes.emplace(true);
    Gro2ContinuationManifestV1 manifest(*receipt,*retired);
    std::optional<Gro2ContinuationCutStoreV1> store(*initial);
    std::optional<Gro2WalV1> wal;
    wal.emplace(Gro2ContinuationWriterV1{*retired,initial->initial,
        [&](const Gro2ContinuationCutV1& cut) { return store->retain(cut); }});
    std::size_t index=history;
    assert(wal->has_ready_version(1)==true && wal->has_ready_version(2)==false);
    for (std::size_t generation=0;generation<rotations;++generation) {
      for (std::size_t pair=0;pair<capacity/2;++pair) {
        assert(wal->append_unknown(plan(index).fields[0])==Gro2UnknownStatusV1::Appended);
        ++index;
        assert(wal->append_ready(plan(index))==Gro2ReadyStatusV1::Appended);
      }
      assert(wal->append_unknown(plan(index).fields[0])==Gro2UnknownStatusV1::SegmentFull);
      const auto seal=seal_gro2_continuation_v1(*store,*wal);
      assert(seal && wal->status()==Gro2WalStatusV1::Retired);
      if (generation+1==rotations) {
        if (packed) {
          // Fail the first parallel block or the final serial byte after
          // release. No successor may escape, even with a complete index.
          struct stat info{};
          const auto target=replica ? retired->snapshot.archive.path/"0.gro2" : source;
          assert(::stat(target.c_str(),&info)==0 && info.st_size>0);
          const auto fail_read=[&](std::size_t next) {
            assert(next==rotations && !wal && !store);
            if (parallel) {
              initial_lease_fault.store(&info);
              return true;
            }
            archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
            archive_reads->error_offset=info.st_size-1;
            return true;
          };
          assert(!manifest.recover_rotated_writer(store,wal,{},fail_read,&*seal));
          assert(!wal && !store && !initial_lease_fault.load());
          if (!parallel)
            assert(archive_reads && archive_reads->bytes==static_cast<std::size_t>(info.st_size-1));
          archive_reads.reset();
          const auto selected=manifest.latest();
          assert(selected && selected->chain.sealed.size()==generation);
          assert(!std::filesystem::exists(gro2_continuation_path_v1(source,rotations)));
        }
        ::kill(::getpid(),SIGKILL);
        ::_exit(2);
      }
      if (packed) {
        auto wrong=*seal;
        wrong.cut.active.sha256.front()^=1;
        assert(!manifest.recover_rotated_writer(store,wal,{},{},&wrong));
        assert(store && wal && wal->status()==Gro2WalStatusV1::Retired);
        assert(manifest.recover_rotated_writer(store,wal,{},{},&*seal));
        assert(wal->has_ready_version(1)==true && wal->has_ready_version(2)==true);
        const auto prior=wal->capture_unknown(plan(history-1).fields[0]);
        assert(prior && prior->unknown_offset==(2*history-1)*Gro2FrameV1{}.size());
        for (const auto previous:{std::size_t{0},history,index-1}) {
          assert(wal->append_unknown(plan(previous).fields[0])==
                 Gro2UnknownStatusV1::AlreadyUnknown);
          auto conflicting=plan(index+1);
          conflicting.fields[10]=plan(previous).fields[10];
          assert(wal->append_ready(conflicting)==Gro2ReadyStatusV1::Conflict);
        }
        assert(wal->append_ready(plan(index))==Gro2ReadyStatusV1::Replay);
      } else {
        wal.reset();
        store.reset();
        assert(manifest.recover_rotated_writer(store,wal));
      }
    }
    ::_exit(3);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  Gro2ContinuationManifestV1 manifest(*receipt,*retired);
  std::optional<Gro2ContinuationCutStoreV1> store;
  std::optional<Gro2WalV1> wal;
  assert(manifest.recover_rotated_writer(store,wal));
  const auto selected=manifest.latest();
  assert(selected && selected->chain.sealed.size()==rotations);
  constexpr auto last=history+rotations*capacity/2;
  assert(wal->has_ready_version(1)==true && wal->has_ready_version(2)==packed);
  assert(wal->has_ready_version(0)==false &&
         wal->has_ready_version(std::numeric_limits<std::uint16_t>::max())==false);
  for (const auto i:{std::size_t{0},history-1,history,last-1,last}) {
    Gro2RecordV1 observed;
    const auto expected=plan(i);
    assert(wal->read_plan(expected.fields[0],observed)==
           (i==last ? Gro2PlanStatusV1::Ready : Gro2PlanStatusV1::Unknown));
    assert(observed.fields==expected.fields);
  }
  const auto id=plan(last).fields[0];
  struct stat original{};
  assert(::stat(source.c_str(),&original)==0);
  const auto bytes=static_cast<std::size_t>(original.st_size);
  assert(retired->snapshot.archive.source.byte_cut==(2*history+1)*Gro2FrameV1{}.size());
  assert(bytes==(packed ? retired->snapshot.archive.packed_bytes :
                         (2*history+1)*Gro2FrameV1{}.size()));
  archive_reads=ArchiveReadProbe{original.st_dev,original.st_ino,0};
  assert(wal->healthy() && archive_reads->bytes==bytes);
  assert(archive_reads->largest_request<=64*Gro2FrameV1{}.size());
  archive_reads->error_offset=bytes-1;
  assert(!wal->has_ready_version(1) && !wal->has_ready_version(0));
  assert(!wal->capture_unknown(plan(0).fields[0]));
  assert(wal->plan_status(id)==Gro2PlanStatusV1::Unavailable &&
         wal->append_unknown(id)==Gro2UnknownStatusV1::Unavailable);
  archive_reads.reset();
  assert(wal->plan_status(id)==Gro2PlanStatusV1::Ready);
  const auto first=wal->capture_unknown(plan(0).fields[0]);
  assert(first && first->ready_offset==0 && first->unknown_offset==Gro2FrameV1{}.size());
  // A byte change in generation zero must block the pending claim even
  // though the most recent seal and the active generation are intact.
  const auto oldest=gro2_continuation_path_v1(source,0);
  const auto before=store->latest();
  assert(before && before->active.byte_cut==0);
  const int fd=::open(oldest.c_str(),O_RDWR|O_CLOEXEC);
  std::uint8_t byte{};
  assert(fd>=0 && ::pread(fd,&byte,1,0)==1);
  const auto changed=static_cast<std::uint8_t>(byte^1U);
  assert(::pwrite(fd,&changed,1,0)==1 && ::fsync(fd)==0);
  assert(wal->plan_status(id)==Gro2PlanStatusV1::Unavailable &&
         wal->append_unknown(id)==Gro2UnknownStatusV1::Unavailable);
  assert(!wal->has_ready_version(1) && !wal->capture_unknown(plan(0).fields[0]));
  const auto rejected=store->latest();
  assert(rejected && rejected->active.byte_cut==0);
  assert(::pwrite(fd,&byte,1,0)==1 && ::fsync(fd)==0 && ::close(fd)==0);
  assert(wal->healthy());
  assert(wal->append_unknown(id)==Gro2UnknownStatusV1::Appended);
  assert(wal->append_unknown(id)==Gro2UnknownStatusV1::AlreadyUnknown);
  const auto cut=store->latest();
  assert(cut && cut->active.byte_cut==Gro2FrameV1{}.size());
  wal.reset();
  store.reset();
  Gro2WalV1 reopened(selected->chain,*cut);
  const auto proof=reopened.capture_unknown(id);
  assert(proof && proof->ready_offset==2*last*Gro2FrameV1{}.size() &&
         proof->unknown_offset==(2*last+1)*Gro2FrameV1{}.size());
}

void verify_continuation_rotation(const std::filesystem::path& directory,
                                  const Gro2RecordV1& ready,
                                  std::size_t archive_frames=2) {
  const std::array<std::uint8_t,1> probe{1};
  std::array<std::uint8_t,32> digest;
  if (!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest)) return;

  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  constexpr std::size_t active_frames=2;
  const auto root=directory/("rotation-"+std::to_string(archive_frames));
  assert(std::filesystem::create_directory(root));
  const auto source=root/"source.gro2";
  const auto manifest_path=root/"generations.g2m";
  const auto first_cut_name=gro2_manifest_cut_path_v1(manifest_path,0).filename();
  const auto last_cut_name=gro2_manifest_cut_path_v1(
      manifest_path,std::numeric_limits<std::size_t>::max()).filename();
  assert(first_cut_name!=last_cut_name &&
         first_cut_name.native().size()==last_cut_name.native().size());
  const auto prepare_retired=[&](const std::filesystem::path& parent,
                                  const std::filesystem::path& path) {
    Gro2WalV1 wal(path);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(parent/"root.g2p",wal);
    assert(checkpoint);
    const auto archive=publish_gro2_segment_archive_v1(
        parent/"archive",archive_frames,*checkpoint,wal);
    assert(archive);
    const auto tail=parent/"tail.gro2";
    assert(!publish_gro2_split_snapshot_v1(tail,*archive,wal,16385));
    assert(!std::filesystem::exists(tail));
    const auto split=archive_frames==active_frames ?
        publish_gro2_split_snapshot_v1(tail,*archive,wal) :
        publish_gro2_split_snapshot_v1(tail,*archive,wal,active_frames);
    assert(split);
    const auto result=retire_gro2_writer_v1(*split,wal);
    assert(result);
    return result;
  };
  const auto retirement=prepare_retired(root,source);
  {
    auto marker=source;
    marker+=".g2w";
    std::ifstream file(marker,std::ios::binary);
    std::array<char,4> magic{};
    assert(file.read(magic.data(),magic.size()));
    assert(std::string_view(magic.data(),magic.size())==
        (archive_frames==active_frames ? "G2W1" : "G2W2"));
  }
  Gro2ContinuationChainV1 chain{*retirement,{}};
  std::optional<Gro2ContinuationCutStoreReceiptV1> first_store;
  {
    Gro2WalV1 first(chain,Gro2WalOpenModeV1::CreateNew);
    first_store=publish_gro2_continuation_cut_store_v1(
        gro2_manifest_cut_path_v1(manifest_path,0),first);
    assert(first_store);
    Gro2ContinuationCutStoreV1 store(*first_store);
    assert(!seal_gro2_continuation_v1(store,first) && first.healthy());
  }
  const auto manifest_receipt=publish_gro2_continuation_manifest_v1(
      manifest_path,*retirement,*first_store);
  assert(manifest_receipt);
  if (archive_frames!=active_frames) {
    const auto recovered=recover_gro2_writer_retirement_v1(retirement->snapshot);
    assert(recovered && recovered->snapshot.active_segment_frames==active_frames);
    for (const auto wrong:{std::size_t{0},active_frames+1}) {
      auto forged=*retirement;
      forged.snapshot.active_segment_frames=wrong;
      assert(!recover_gro2_writer_retirement_v1(forged.snapshot));
      assert(!acquire_gro2_split_writer_v1(forged));
      const Gro2ContinuationManifestV1 manifest(*manifest_receipt,forged);
      assert(!manifest.healthy());
    }
  }
  {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    assert(manifest.recover_interrupted_rotation([](std::size_t) { return false; }));
    std::optional<Gro2ContinuationCutStoreV1> store;
    std::optional<Gro2WalV1> wal;
    assert(!manifest.recover_rotated_writer(store,wal) && !store && !wal);
  }
  auto later=ready;
  ++later.fields[0];
  ++later.fields[10];
  const auto writer=::fork();
  assert(writer>=0);
  if (writer==0) {
    Gro2ContinuationCutStoreV1 store(*first_store);
    const auto cut=store.latest();
    if (!cut) ::_exit(2);
    Gro2WalV1 first(Gro2ContinuationWriterV1{*retirement,*cut,
        [&](const Gro2ContinuationCutV1& next) { return store.retain(next); }});
    if (first.append_unknown(ready.fields[0])!=Gro2UnknownStatusV1::Appended ||
        first.append_ready(later)!=Gro2ReadyStatusV1::Appended ||
        first.append_unknown(later.fields[0])!=Gro2UnknownStatusV1::SegmentFull)
      ::_exit(3);
    const auto successor=gro2_continuation_path_v1(source,1);
    {
      std::ofstream occupied(successor);
      if (!occupied) ::_exit(4);
    }
    if (seal_gro2_continuation_v1(store,first) || !first.healthy() ||
        !std::filesystem::remove(successor)) ::_exit(5);
    if (!seal_gro2_continuation_v1(store,first) ||
        first.status()!=Gro2WalStatusV1::Retired || first.healthy()) ::_exit(6);
    ::kill(::getpid(),SIGKILL);
    ::_exit(7);
  }
  int result{};
  assert(::waitpid(writer,&result,0)==writer && WIFSIGNALED(result) &&
         WTERMSIG(result)==SIGKILL);
  {
    Gro2ContinuationCutStoreV1 store(*first_store);
    Gro2WalV1 stale(chain,Gro2WalOpenModeV1::RecoverExisting);
    assert(stale.status()==Gro2WalStatusV1::Retired);
    const auto seal=recover_gro2_continuation_seal_v1(chain,store);
    assert(seal && seal->cut.active.byte_cut==2*frame_bytes);
    chain.sealed.push_back(*seal);
  }
  {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.empty());
    const auto reserved_successor=[](std::size_t index) {
      assert(index==1);
      return false;
    };
    assert(!manifest.recover_interrupted_rotation(reserved_successor));
    std::optional<Gro2ContinuationCutStoreV1> candidate_store;
    std::optional<Gro2WalV1> candidate_wal;
    assert(!manifest.recover_rotated_writer(candidate_store,candidate_wal,{},reserved_successor) &&
           !candidate_store && !candidate_wal);
    assert(!std::filesystem::exists(gro2_continuation_path_v1(source,1)));
    Gro2ContinuationCutStoreV1 store(selected->store);
    const auto latest=store.latest();
    assert(latest);
    Gro2WalV1 stale(selected->chain,*latest);
    assert(stale.status()==Gro2WalStatusV1::Retired);
    Gro2ContinuationManifestV1 competing(*manifest_receipt,*retirement);
    assert(!competing.latest());
  }
  std::optional<Gro2ContinuationCutStoreReceiptV1> next_store;
  {
    Gro2WalV1 next(chain,Gro2WalOpenModeV1::CreateNew);
    assert(next.healthy());
    struct stat sealed{};
    const auto sealed_path=gro2_continuation_path_v1(source,0);
    assert(::stat(sealed_path.c_str(),&sealed)==0);
    archive_reads=ArchiveReadProbe{sealed.st_dev,sealed.st_ino,0};
    const auto captured=next.capture_unknown(ready.fields[0]);
    Gro2RecordV1 expected_unknown;
    expected_unknown.kind=Gro2KindV1::Unknown;
    expected_unknown.version=ready.version;
    expected_unknown.fields[0]=ready.fields[0];
    assert(captured && captured->ready_offset==0 &&
           captured->unknown_offset==frame_bytes && captured->path==source &&
           captured->unknown.kind==expected_unknown.kind &&
           captured->unknown.version==expected_unknown.version &&
           captured->unknown.fields==expected_unknown.fields);
    assert(archive_reads->bytes==4*frame_bytes);
    archive_reads.reset();

#if defined(__linux__)
    // Exhausting the watch quota must not silently downgrade to stat alone.
    auto withheld=expected_unknown;
    fail_watch=true;
    assert(next.read_plan(ready.fields[0],withheld)==Gro2PlanStatusV1::Unavailable &&
           !fail_watch && withheld.kind==expected_unknown.kind &&
           withheld.fields==expected_unknown.fields);
    assert(next.capture_unknown(ready.fields[0]));
#endif

    // Change a sealed data file during the outer marker reread. The inner
    // sealed verification has already read and checked this file.
    struct stat outer_marker{};
    assert(::stat((root/"source.gro2.g2w").c_str(),&outer_marker)==0);
    const auto sealed_fd=::open(sealed_path.c_str(),O_RDWR|O_CLOEXEC);
    std::uint8_t saved{};
    assert(sealed_fd>=0 && ::pread(sealed_fd,&saved,1,16)==1);
    // Ready has been extracted but a later seal changes before return.
    // No partially checked payload may escape the caller's output parameter.
    change_history=HistoryMutationProbe{outer_marker.st_dev,outer_marker.st_ino,
        2,sealed_fd,static_cast<std::uint8_t>(saved^1U)};
    auto untouched=expected_unknown;
    assert(next.read_plan(ready.fields[0],untouched)==Gro2PlanStatusV1::Unavailable &&
           untouched.kind==expected_unknown.kind && untouched.fields==expected_unknown.fields &&
           change_history->remaining_marker_reads==0);
    change_history.reset();
    assert(::pwrite(sealed_fd,&saved,1,16)==1 && next.healthy());
#if defined(GTRADER_TEST_SAME_TICK_LSTAT)
    // Reproduce a local pwrite within one filesystem clock tick. Preserve
    // the real inode, real bytes and all metadata except the two timestamps.
    assert(::fstat(sealed_fd,&sealed)==0);
    same_tick_observed=false;
    same_tick=&sealed;
#endif
    change_history=HistoryMutationProbe{outer_marker.st_dev,outer_marker.st_ino,
        4,sealed_fd,static_cast<std::uint8_t>(saved^1U)};
    assert(!next.capture_unknown(ready.fields[0]));
#if defined(GTRADER_TEST_SAME_TICK_LSTAT)
    assert(same_tick_observed);
    same_tick=nullptr;
#endif
    assert(change_history->remaining_marker_reads==0);
    change_history.reset();
    assert(::pwrite(sealed_fd,&saved,1,16)==1 && ::close(sealed_fd)==0 && next.healthy());

    auto seal_marker=sealed_path;
    seal_marker+=".g2r";
    struct stat seal_info{};
    assert(::stat(seal_marker.c_str(),&seal_info)==0);
    archive_reads=ArchiveReadProbe{seal_info.st_dev,seal_info.st_ino,0};
    assert(next.healthy() && archive_reads->bytes==2*static_cast<std::size_t>(seal_info.st_size));
    archive_reads.reset();

    // The sealed data read is after the first marker check. A mutation
    // here must still be detected by the closing marker check.
    assert(::chmod(seal_marker.c_str(),0600)==0);
    const auto marker_fd=::open(seal_marker.c_str(),O_RDWR|O_CLOEXEC);
    std::uint8_t marker_byte{};
    assert(marker_fd>=0 && ::pread(marker_fd,&marker_byte,1,16)==1);
    change_history=HistoryMutationProbe{sealed.st_dev,sealed.st_ino,1,marker_fd,
        static_cast<std::uint8_t>(marker_byte^1U)};
    assert(!next.healthy() && change_history->remaining_marker_reads==0);
    change_history.reset();
    assert(::pwrite(marker_fd,&marker_byte,1,16)==1 && ::fchmod(marker_fd,0400)==0 &&
           ::close(marker_fd)==0 && next.healthy());

    next_store=publish_gro2_continuation_cut_store_v1(
        gro2_manifest_cut_path_v1(manifest_path,1),next);
    assert(next_store && next_store->initial.logical_base==3*frame_bytes);
  }
  {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    auto wrong=chain.sealed.back();
    ++wrong.marker.inode;
    assert(!manifest.advance(wrong,*next_store));
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.empty());
    const auto cut_size=std::filesystem::file_size(next_store->path);
    const auto manifest_size=std::filesystem::file_size(manifest_path);
    {
      std::ofstream torn(next_store->path,std::ios::app|std::ios::binary);
      torn.put('!');
      assert(torn);
    }
    std::optional<Gro2ContinuationCutStoreV1> store;
    std::optional<Gro2WalV1> wal;
    assert(!manifest.recover_rotated_writer(store,wal) && !store && !wal);
    assert(std::filesystem::file_size(manifest_path)==manifest_size &&
           std::filesystem::file_size(next_store->path)==cut_size+1);
    std::filesystem::resize_file(next_store->path,cut_size);
  }
  const auto publisher=::fork();
  assert(publisher>=0);
  if (publisher==0) {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    struct stat original{};
    assert(::stat((root/"archive"/"0.gro2").c_str(),&original)==0);
    archive_reads=ArchiveReadProbe{original.st_dev,original.st_ino,0};
    std::optional<Gro2ContinuationCutStoreV1> retained;
    std::optional<Gro2WalV1> next;
    unsigned writer_syncs{};
    if (!manifest.recover_rotated_writer(retained,next,[&](int fd) {
          ++writer_syncs;
          return ::fsync(fd);
        })) ::_exit(2);
    const auto bytes=archive_reads->bytes;
    archive_reads.reset();
    std::fprintf(stderr,"rotation archive frames read: %zu\n",bytes/frame_bytes);
    assert(bytes>=2*frame_bytes && bytes<=12*frame_bytes);
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.size()==1);
    assert(retained && next && writer_syncs==0 && next->status()==Gro2WalStatusV1::Ready);
    const auto empty=retained->latest();
    assert(empty && empty->active.byte_cut==0);
    Gro2ContinuationCutStoreV1 competing_store(selected->store);
    Gro2WalV1 competing_wal(selected->chain,*empty);
    assert(!competing_store.latest() && competing_wal.status()!=Gro2WalStatusV1::Ready);
    assert(!manifest.recover_rotated_writer(retained,next) && next->healthy());
    assert(next->append_unknown(later.fields[0])==Gro2UnknownStatusV1::Appended &&
           writer_syncs==1);
    const auto advanced=retained->latest();
    assert(advanced && advanced->active.byte_cut==frame_bytes);
    ::kill(::getpid(),SIGKILL);
    ::_exit(3);
  }
  assert(::waitpid(publisher,&result,0)==publisher && WIFSIGNALED(result) &&
         WTERMSIG(result)==SIGKILL);
  {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.size()==1 &&
           selected->store.path==next_store->path);
    assert(manifest.advance(chain.sealed.back(),*next_store));
  }
  auto newest=later;
  ++newest.fields[0];
  ++newest.fields[10];
  {
    Gro2ContinuationCutStoreV1 store(*next_store);
    const auto latest=store.latest();
    assert(latest && latest->active.byte_cut==frame_bytes);
    Gro2WalV1 next(Gro2ContinuationWriterV1{*retirement,*latest,
        [&](const Gro2ContinuationCutV1& cut) { return store.retain(cut); },chain.sealed});
    assert(next.healthy() && next.append_ready(later)==Gro2ReadyStatusV1::AlreadyUnknown);
    assert(next.append_unknown(later.fields[0])==Gro2UnknownStatusV1::AlreadyUnknown);
    // The Ready is sealed but its Unknown is still active. Rewrite the
    // Ready after the last sealed read in the second, post-sync scan.
    struct stat outer{};
    assert(::stat((root/"source.gro2.g2w").c_str(),&outer)==0);
    const int fd=::open(gro2_continuation_path_v1(source,0).c_str(),O_RDWR|O_CLOEXEC);
    const auto offset=static_cast<off_t>(frame_bytes+16);
    std::uint8_t saved{};
    assert(fd>=0 && ::pread(fd,&saved,1,offset)==1);
    for (const auto reads:{4U,2U}) {
      change_history=HistoryMutationProbe{outer.st_dev,outer.st_ino,reads,fd,
          static_cast<std::uint8_t>(saved^1U),offset};
      if (reads==4) assert(!next.capture_unknown(later.fields[0]));
      else assert(!next.healthy());
      assert(!change_history->remaining_marker_reads);
      change_history.reset();
      assert(::pwrite(fd,&saved,1,offset)==1 && next.healthy());
    }
    assert(::close(fd)==0);
    assert(next.append_ready(newest)==Gro2ReadyStatusV1::Appended);
  }
  {
    Gro2ContinuationCutStoreV1 store(*next_store);
    const auto latest=store.latest();
    assert(latest && latest->active.byte_cut==2*frame_bytes);
    Gro2WalV1 resumed(chain,*latest);
    assert(resumed.healthy() && resumed.ready(newest.fields[0]));
    const auto archive_file=root/"archive"/"0.gro2";
    struct stat archived{};
    assert(::stat(archive_file.c_str(),&archived)==0);
    archive_reads=ArchiveReadProbe{archived.st_dev,archived.st_ino,0};
    Gro2RecordV1 observed;
    assert(resumed.read_plan(newest.fields[0],observed)==Gro2PlanStatusV1::Ready &&
           observed.fields==newest.fields && observed.version==newest.version &&
           archive_reads->bytes==frame_bytes);
    assert(resumed.read_plan(later.fields[0],observed)==Gro2PlanStatusV1::Unknown &&
           observed.fields==later.fields && observed.version==later.version &&
           archive_reads->bytes==2*frame_bytes);
    assert(resumed.read_plan(newest.fields[0]+1,observed)==Gro2PlanStatusV1::Missing &&
           observed.fields==later.fields && archive_reads->bytes==3*frame_bytes);
    archive_reads.reset();

    // Identical plan, unchanged inode and timestamps. A transient bad final
    // byte on any later read must still deny delivery, even after warm reads.
    for (std::size_t scan=1;scan<=21;++scan) {
      archive_reads=ArchiveReadProbe{archived.st_dev,archived.st_ino,0};
      archive_reads->corrupt_after_bytes=(scan-1)*frame_bytes;
      archive_reads->corrupt_offset=frame_bytes-1;
      for (std::size_t prior=1;prior<scan;++prior)
        assert(resumed.read_plan(newest.fields[0],observed)==Gro2PlanStatusV1::Ready);
      observed=later;
      assert(resumed.read_plan(newest.fields[0],observed)==Gro2PlanStatusV1::Unavailable &&
             observed.fields==later.fields && archive_reads->bytes==scan*frame_bytes);
      archive_reads.reset();
      assert(resumed.healthy());
    }

    assert(::chmod(archive_file.c_str(),0600)==0);
    const auto archive_fd=::open(archive_file.c_str(),O_RDWR|O_CLOEXEC);
    std::uint8_t original{};
    assert(archive_fd>=0 && ::pread(archive_fd,&original,1,16)==1);
    const auto changed=static_cast<std::uint8_t>(original^1U);
    assert(::pwrite(archive_fd,&changed,1,16)==1);
    assert(resumed.read_plan(later.fields[0],observed)==Gro2PlanStatusV1::Unavailable &&
           observed.fields==later.fields);
    assert(::pwrite(archive_fd,&original,1,16)==1 && ::fchmod(archive_fd,0400)==0 &&
           ::close(archive_fd)==0);

    const auto captured=resumed.capture_unknown(later.fields[0]);
    assert(captured && captured->ready_offset==2*frame_bytes &&
           captured->unknown_offset==3*frame_bytes && captured->path==source &&
           captured->inode==retirement->snapshot.archive.source.inode);
    const auto previous=root/"source.gro2.g2s";
    const auto moved=root/"displaced.gro2";
    std::filesystem::rename(previous,moved);
    std::filesystem::copy_file(moved,previous);
    assert(!resumed.healthy());
    assert(resumed.read_plan(later.fields[0],observed)==Gro2PlanStatusV1::Unavailable &&
           observed.fields==later.fields);
    std::filesystem::rename(moved,previous);
    assert(resumed.healthy());
  }
  {
    Gro2ContinuationCutStoreV1 store(*next_store);
    const auto latest=store.latest();
    assert(latest);
    auto wrong=chain;
    ++wrong.sealed.front().marker.inode;
    Gro2WalV1 blocked(wrong,*latest);
    assert(!blocked.healthy());
  }
  {
    Gro2ContinuationCutStoreV1 store(*next_store);
    const auto latest=store.latest();
    assert(latest);
    Gro2WalV1 next(chain,*latest);
    const auto sealed=seal_gro2_continuation_v1(store,next);
    assert(sealed);
    chain.sealed.push_back(*sealed);
  }
  std::optional<Gro2ContinuationCutStoreReceiptV1> third_store;
  {
    Gro2WalV1 third(chain,Gro2WalOpenModeV1::CreateNew);
    const auto prior=third.capture_unknown(later.fields[0]);
    assert(prior && prior->unknown_offset==3*frame_bytes);
    third_store=publish_gro2_continuation_cut_store_v1(
        gro2_manifest_cut_path_v1(manifest_path,2),third);
    assert(third_store && third_store->initial.logical_base==5*frame_bytes);
  }
  const auto committed_size=std::filesystem::file_size(manifest_path);
  const auto partial_size=static_cast<rlim_t>(committed_size+13);
  const auto short_append=::fork();
  assert(short_append>=0);
  if (short_append==0) {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    const struct rlimit limit{partial_size,partial_size};
    if (!manifest.latest() || ::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
        ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(2);
    ::_exit(!manifest.advance(chain.sealed.back(),*third_store) && !manifest.latest() ? 0 : 3);
  }
  assert(::waitpid(short_append,&result,0)==short_append &&
         WIFEXITED(result) && WEXITSTATUS(result)==0);
  assert(std::filesystem::file_size(manifest_path)==partial_size);
  {
    Gro2ContinuationManifestV1 torn_manifest(*manifest_receipt,*retirement);
    assert(!torn_manifest.recover_interrupted_rotation() && !torn_manifest.latest());
  }
  // Restore the test fixture to exercise a separate successful publication.
  std::filesystem::resize_file(manifest_path,committed_size);
  {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    assert(manifest.advance(chain.sealed.back(),*third_store));
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.size()==2 &&
           selected->store.path==third_store->path);
  }
  {
    const auto previous=gro2_continuation_path_v1(source,1);
    const auto newest_path=gro2_continuation_path_v1(source,2);
    const std::array originals{previous,
        std::filesystem::path(previous.string()+".g2w"),
        std::filesystem::path(previous.string()+".g2r")};
    const auto saved=[](const auto& path) {
      return std::filesystem::path(path.string()+".saved");
    };
    for (const auto& path:originals) std::filesystem::rename(path,saved(path));
    const auto newest_guard=std::filesystem::path(newest_path.string()+".g2w");
    std::filesystem::rename(newest_path,originals[0]);
    std::filesystem::rename(newest_guard,originals[1]);
    {
      auto stale=chain;
      stale.sealed.pop_back();
      Gro2WalV1 substituted(stale,Gro2WalOpenModeV1::RecoverExisting);
      assert(!substituted.healthy());
    }
    std::filesystem::rename(originals[0],newest_path);
    std::filesystem::rename(originals[1],newest_guard);
    for (const auto& path:originals) std::filesystem::rename(saved(path),path);
  }
  {
    Gro2ContinuationCutStoreV1 store(*third_store);
    const auto latest=store.latest();
    assert(latest);
    Gro2WalV1 third(Gro2ContinuationWriterV1{*retirement,*latest,
        [&](const Gro2ContinuationCutV1& cut) { return store.retain(cut); },chain.sealed});
    auto fourth=newest;
    ++fourth.fields[0];
    ++fourth.fields[10];
    assert(third.append_unknown(newest.fields[0])==Gro2UnknownStatusV1::Appended &&
           third.append_ready(fourth)==Gro2ReadyStatusV1::Appended);
  }
  const auto torn=::fork();
  assert(torn>=0);
  if (torn==0) {
    Gro2ContinuationCutStoreV1 store(*third_store);
    const auto latest=store.latest();
    if (!latest) ::_exit(2);
    Gro2WalV1 next(chain,*latest);
    const struct rlimit limit{13,13};
    if (!next.healthy() || ::signal(SIGXFSZ,SIG_IGN)==SIG_ERR ||
        ::setrlimit(RLIMIT_FSIZE,&limit)!=0) ::_exit(3);
    ::_exit(!seal_gro2_continuation_v1(store,next) &&
            next.status()==Gro2WalStatusV1::Retired ? 0 : 4);
  }
  assert(::waitpid(torn,&result,0)==torn && WIFEXITED(result) &&
         WEXITSTATUS(result)==0);
  {
    const auto path=root/"source.gro2.g2s.2.g2r";
    assert(std::filesystem::file_size(path)==13);
    Gro2ContinuationCutStoreV1 store(*third_store);
    assert(!recover_gro2_continuation_seal_v1(chain,store));
    Gro2WalV1 blocked(chain,Gro2WalOpenModeV1::RecoverExisting);
    assert(blocked.status()==Gro2WalStatusV1::Retired);
  }
  {
    Gro2ContinuationManifestV1 manifest(*manifest_receipt,*retirement);
    assert(!manifest.recover_interrupted_rotation());
    assert(!std::filesystem::exists(gro2_continuation_path_v1(source,3)));
  }
  assert(std::filesystem::file_size(source)==frame_bytes);
  for (std::size_t failure=0;failure<=4;++failure) {
    const auto parent=root/("seal-sync-"+std::to_string(failure));
    assert(std::filesystem::create_directory(parent));
    const auto binding=prepare_retired(parent,parent/"source.gro2");
    const auto generations=parent/"generations.g2m";
    std::optional<Gro2ContinuationCutStoreReceiptV1> initial;
    {
      Gro2WalV1 first(*binding,Gro2WalOpenModeV1::CreateNew);
      initial=publish_gro2_continuation_cut_store_v1(
          gro2_manifest_cut_path_v1(generations,0),first);
      assert(initial);
    }
    const auto receipt=publish_gro2_continuation_manifest_v1(generations,*binding,*initial);
    assert(receipt);
    {
      Gro2ContinuationCutStoreV1 cut_store(*initial);
      Gro2WalV1 first(Gro2ContinuationWriterV1{*binding,initial->initial,
          [&](const Gro2ContinuationCutV1& cut) { return cut_store.retain(cut); }});
      assert(first.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended &&
             first.append_ready(later)==Gro2ReadyStatusV1::Appended);
      SealSyncProbe probe{failure};
      seal_sync=&probe;
      const auto sealed=seal_gro2_continuation_v1(cut_store,first);
      seal_sync=nullptr;
      assert(bool(sealed)==(failure==0));
      assert(probe.calls==(failure ? failure : 4));
      assert(first.healthy()==(failure==1));
      const auto& files=probe.files;
      assert(S_ISREG(files[0].st_mode) && files[0].st_size==2*frame_bytes);
      if (probe.calls>=2) assert(S_ISREG(files[1].st_mode) && files[1].st_size==0);
      if (probe.calls>=3) assert(S_ISDIR(files[2].st_mode));
      if (probe.calls==4) {
        assert(files[3].st_dev==files[1].st_dev && files[3].st_ino==files[1].st_ino &&
               files[3].st_size>0);
      }
      if (!failure) {
        std::printf("seal archive_frames=%zu active_ns=%llu empty_marker_ns=%llu "
                    "directory_ns=%llu final_marker_ns=%llu\n",archive_frames,
                    static_cast<unsigned long long>(probe.elapsed_ns[0]),
                    static_cast<unsigned long long>(probe.elapsed_ns[1]),
                    static_cast<unsigned long long>(probe.elapsed_ns[2]),
                    static_cast<unsigned long long>(probe.elapsed_ns[3]));
      }
      if (failure==1) assert(seal_gro2_continuation_v1(cut_store,first));
    }
    Gro2ContinuationManifestV1 manifest(*receipt,*binding);
    std::optional<Gro2ContinuationCutStoreV1> store;
    std::optional<Gro2WalV1> wal;
    // An empty seal cannot authorize a successor. A complete image still
    // needs recovery verification and re-sync after the final sync failed.
    if (failure==2 || failure==3) {
      assert(!manifest.recover_rotated_writer(store,wal) && !store && !wal);
      assert(!std::filesystem::exists(gro2_continuation_path_v1(parent/"source.gro2",1)));
      continue;
    }
    assert(manifest.recover_rotated_writer(store,wal));
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.size()==1 && wal->healthy());
    assert(wal->append_unknown(later.fields[0])==Gro2UnknownStatusV1::Appended);
    assert(wal->append_unknown(later.fields[0])==Gro2UnknownStatusV1::AlreadyUnknown);
  }
  {
    const auto parent=root/"retained-binding";
    assert(std::filesystem::create_directory(parent));
    const auto binding=prepare_retired(parent,parent/"source.gro2");
    const auto generations=parent/"generations.g2m";
    std::optional<Gro2ContinuationCutStoreReceiptV1> initial;
    {
      Gro2WalV1 first(*binding,Gro2WalOpenModeV1::CreateNew);
      initial=publish_gro2_continuation_cut_store_v1(
          gro2_manifest_cut_path_v1(generations,0),first);
      assert(initial);
    }
    const auto receipt=publish_gro2_continuation_manifest_v1(generations,*binding,*initial);
    assert(receipt);
    {
      Gro2ContinuationCutStoreV1 cut_store(*initial);
      Gro2WalV1 first(Gro2ContinuationWriterV1{*binding,initial->initial,
          [&](const Gro2ContinuationCutV1& cut) { return cut_store.retain(cut); }});
      assert(first.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended &&
             first.append_ready(later)==Gro2ReadyStatusV1::Appended);
      assert(seal_gro2_continuation_v1(cut_store,first));
    }
    Gro2ContinuationManifestV1 manifest(*receipt,*binding);
    std::optional<Gro2ContinuationCutStoreV1> store;
    std::optional<Gro2WalV1> wal;
    assert(manifest.recover_rotated_writer(store,wal));
    const auto selected=manifest.latest();
    const auto alternate=publish_gro2_continuation_cut_store_v1(parent/"alternate.g2c",*wal);
    assert(selected && alternate);
    store.emplace(*alternate);
    assert(store->latest());
    assert(wal->append_unknown(later.fields[0])==Gro2UnknownStatusV1::IoError &&
           !wal->healthy());
    const Gro2ContinuationCutStoreV1 authoritative(selected->store);
    const auto official_cut=authoritative.latest();
    const auto alternate_cut=store->latest();
    assert(official_cut && official_cut->active.byte_cut==0 &&
           alternate_cut && alternate_cut->active.byte_cut==0);
  }
  {
    const auto parent=directory/("rotation-long-basename-"+std::to_string(archive_frames));
    assert(std::filesystem::create_directory(parent));
    const auto limit=::pathconf(parent.c_str(),_PC_NAME_MAX);
    assert(limit>16);
    const auto path=parent/std::string(static_cast<std::size_t>(limit)-8,'r');
    const auto long_retired=prepare_retired(parent,path);
    Gro2WalV1 wal(*long_retired,Gro2WalOpenModeV1::CreateNew);
    const auto tracked=publish_gro2_continuation_cut_store_v1(parent/"cut.g2c",wal);
    assert(tracked);
    Gro2ContinuationCutStoreV1 store(*tracked);
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    const auto first=wal.capture_continuation_cut();
    assert(first && store.retain(*first));
    assert(wal.append_ready(later)==Gro2ReadyStatusV1::Appended);
    const auto full=wal.capture_continuation_cut();
    assert(full && store.retain(*full));
    assert(!seal_gro2_continuation_v1(store,wal) && wal.healthy());
  }
}

void verify_frozen_suffix_geometry(const std::filesystem::path& directory,
                                   const Gro2RecordV1& ready) {
  const std::array<std::uint8_t,1> probe{1};
  std::array<std::uint8_t,32> digest;
  if (!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest)) return;

  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  const auto root=directory/"frozen-suffix-geometry";
  assert(std::filesystem::create_directory(root));
  auto frozen_ready=ready;
  ++frozen_ready.fields[0];
  ++frozen_ready.fields[10];
  std::optional<Gro2WriterRetirementV1> retirement;
  {
    Gro2WalV1 original(root/"source.gro2");
    assert(original.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto prefix=publish_gro2_prefix_checkpoint_v1(root/"prefix.g2p",original);
    assert(prefix);
    assert(original.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    assert(original.append_ready(frozen_ready)==Gro2ReadyStatusV1::Appended);
    const auto archive=publish_gro2_segment_archive_v1(root/"archive",64,*prefix,original);
    assert(archive);
    const auto frozen=publish_gro2_split_snapshot_v1(root/"frozen.gro2",*archive,original,1);
    assert(frozen && frozen->continuation_bytes==2*frame_bytes);
    retirement=retire_gro2_writer_v1(*frozen,original);
    assert(retirement);
  }
  Gro2WalV1 active(*retirement,Gro2WalOpenModeV1::CreateNew);
  const auto cut=active.capture_continuation_cut();
  assert(cut && cut->logical_base==3*frame_bytes);
  const auto old=active.capture_unknown(ready.fields[0]);
  assert(old && old->ready_offset==0 && old->unknown_offset==frame_bytes);
  const auto saved=active.ready(frozen_ready.fields[0]);
  assert(saved && saved->fields==frozen_ready.fields &&
         active.append_ready(frozen_ready)==Gro2ReadyStatusV1::Replay);
  auto next=frozen_ready;
  ++next.fields[0];
  ++next.fields[10];
  assert(active.append_ready(next)==Gro2ReadyStatusV1::Appended);
  assert(active.append_unknown(next.fields[0])==Gro2UnknownStatusV1::SegmentFull);
}

void verify_active_reads(const std::filesystem::path& root,const Gro2RecordV1& ready) {
  using ActiveReads=Gro2VerificationWorkspaceV1::ActiveReads;
  constexpr std::size_t frame=Gro2FrameV1{}.size();
  const auto source=root/"source.gro2";
  const auto retired=[&] {
    Gro2WalV1 original(source);
    assert(original.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto prefix=publish_gro2_prefix_checkpoint_v1(root/"prefix.g2p",original);
    assert(prefix);
    const auto archive=publish_gro2_segment_archive_v1(root/"archive",128,*prefix,original);
    assert(archive);
    const auto split=publish_gro2_split_snapshot_v1(root/"tail.gro2",*archive,original,4096);
    assert(split);
    return retire_gro2_writer_v1(*split,original);
  }();
  assert(retired);
  {
    Gro2WalV1 empty(*retired,Gro2WalOpenModeV1::CreateNew);
    assert(empty.healthy());
  }
  const auto path=gro2_continuation_path_v1(source,0);
  const auto plan=[&](std::size_t i) {
    auto next=ready;
    next.fields[0]+=i;
    next.fields[10]+=i;
    return next;
  };
  std::size_t seeded=0;
  for (std::size_t n:{2047U,2048U,2049U,4096U}) {
    std::ofstream seed(path,std::ios::binary|std::ios::app);
    while (seeded<n) {
      const auto encoded=encode_gro2(plan(++seeded));
      assert(encoded);
      seed.write(reinterpret_cast<const char*>(encoded->data()),frame);
    }
    seed.close();
    assert(seed);
    {
      Gro2WalV1 wal(*retired,Gro2WalOpenModeV1::RecoverExisting);
      assert(wal.healthy());
      for (bool parallel:{false,true,true,false}) {
        Gro2VerificationWorkspaceV1 workspace(true,parallel ? ActiveReads::Parallel : ActiveReads::Serial);
        const auto before=wal.read_stats();
        constexpr std::size_t rounds=500;
        const auto start=std::chrono::steady_clock::now();
        for (std::size_t i=0;i<rounds;++i) assert(wal.healthy());
        const auto elapsed=std::chrono::steady_clock::now()-start;
        const auto after=wal.read_stats();
        assert(after.pread_calls-before.pread_calls==rounds*((n+511)/512) &&
               after.complete_frames_read-before.complete_frames_read==rounds*n &&
               after.bytes_read-before.bytes_read==rounds*n*frame);
        std::printf("active %zu %d %.3f\n",n,int(parallel),
                    std::chrono::duration<double,std::micro>(elapsed).count()/rounds);
      }
      if (n==2047 || n==2048) {
        Gro2VerificationWorkspaceV1 workspace(true,ActiveReads::Parallel);
        if (n==2047) {
          assert(wal.append_ready(plan(++seeded))==Gro2ReadyStatusV1::Appended && wal.healthy());
        } else {
          // Only the just-synced extra frame can consume this error.
          ActiveReadFault fault{{},static_cast<off_t>((n+1)*frame-1)};
          assert(::stat(path.c_str(),&fault.file)==0);
          active_fault.store(&fault);
          assert(wal.append_ready(plan(++seeded))!=Gro2ReadyStatusV1::Appended &&
                 !active_fault.load() && wal.verification_failed() && !wal.healthy());
        }
      }
    }
    if (n==4096) {
      Gro2VerificationWorkspaceV1 workspace(true,ActiveReads::Parallel);
      for (std::size_t block=0;block<8;++block) {
        Gro2WalV1 wal(*retired,Gro2WalOpenModeV1::RecoverExisting);
        assert(wal.healthy());
        const auto partial=block%2 ? frame+3 : 0;
        ActiveReadFault fault{{},static_cast<off_t>(block*512*frame+partial)};
        assert(::stat(path.c_str(),&fault.file)==0);
        active_fault.store(&fault);
        const auto before=wal.read_stats();
        assert(!wal.healthy() && !active_fault.load() && wal.verification_failed());
        const auto after=wal.read_stats();
        assert(after.pread_calls-before.pread_calls==8+(partial ? 1u : 0u) &&
               after.bytes_read-before.bytes_read==7*512*frame+partial &&
               after.complete_frames_read-before.complete_frames_read==7*512+partial/frame);
      }
      Gro2WalV1 wal(*retired,Gro2WalOpenModeV1::RecoverExisting);
      ActiveReadFault changed{{},static_cast<off_t>(n*frame-1),true};
      assert(::stat(path.c_str(),&changed.file)==0);
      active_fault.store(&changed);
      assert(!wal.healthy() && !active_fault.load() && wal.verification_failed());
    }
  }
}

// Cross the real 32 MiB reference budget with six full generations. The
// first five still fit next to the prefix. The sixth needs a digest on
// each scan, including reads for plans that live in an earlier generation.
void verify_retained_seal_budget(const std::filesystem::path& root,
                                 const Gro2RecordV1& ready) {
  constexpr std::size_t frames=16384;
  constexpr std::size_t length=frames*Gro2FrameV1{}.size();
  constexpr std::size_t retained=(32U*1024U*1024U-Gro2FrameV1{}.size())/length;
  static_assert(retained==5);
  const auto source=root/"source.gro2";
  const auto retired=[&] {
    Gro2WalV1 original(source);
    assert(original.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto prefix=publish_gro2_prefix_checkpoint_v1(root/"prefix.g2p",original);
    assert(prefix);
    const auto archive=publish_gro2_segment_archive_v1(root/"archive",128,*prefix,original);
    assert(archive);
    const auto split=publish_gro2_split_snapshot_v1(root/"tail.gro2",*archive,original,frames);
    assert(split);
    return retire_gro2_writer_v1(*split,original);
  }();
  assert(retired);
  Gro2ContinuationChainV1 chain{*retired,{}};
  const auto plan=[&](std::size_t generation,std::size_t i) {
    auto record=ready;
    const auto sequence=1+generation*frames+i;
    record.fields[0]+=sequence;
    record.fields[10]+=sequence;
    return record;
  };
  for (std::size_t generation=0;generation<=retained;++generation) {
    {
      Gro2WalV1 empty(chain,Gro2WalOpenModeV1::CreateNew);
      assert(empty.healthy());
    }
    // Seed a complete active file in bulk, then recover and seal via
    // the ordinary writer so no test-only memory limit is required.
    const auto path=gro2_continuation_path_v1(source,generation);
    std::ofstream seed(path,std::ios::binary|std::ios::app);
    for (std::size_t i=0;i<frames;++i) {
      const auto frame=encode_gro2(plan(generation,i));
      assert(frame);
      seed.write(reinterpret_cast<const char*>(frame->data()),frame->size());
    }
    seed.close();
    assert(seed);
    Gro2WalV1 full(chain,Gro2WalOpenModeV1::RecoverExisting);
    const auto receipt=publish_gro2_continuation_cut_store_v1(
        gro2_manifest_cut_path_v1(root/"generations.g2m",generation),full);
    assert(receipt && receipt->initial.active.byte_cut==length);
    Gro2ContinuationCutStoreV1 store(*receipt);
    const auto seal=seal_gro2_continuation_v1(store,full);
    assert(seal);
    chain.sealed.push_back(*seal);
  }
  {
    Gro2WalV1 empty(chain,Gro2WalOpenModeV1::CreateNew);
    assert(empty.healthy());
  }
  const auto observe=[&](std::size_t generation) {
    struct stat info{};
    assert(::stat(gro2_continuation_path_v1(source,generation).c_str(),&info)==0);
    archive_reads=ArchiveReadProbe{info.st_dev,info.st_ino,0};
  };
  // On cold open both sides of the boundary still require the original
  // receipt digest. A bad read cannot establish a reference image.
  for (const auto generation:{retained-1,retained}) {
    for (const auto skip:{std::size_t{0},length}) {
      observe(generation);
      archive_reads->corrupt_after_bytes=skip; // preflight, then recovery replay
      archive_reads->corrupt_offset=length-1;
      Gro2WalV1 rejected(chain,Gro2WalOpenModeV1::RecoverExisting);
      assert(!rejected.healthy() && archive_reads->bytes==skip+length);
      if (skip) assert(rejected.status()==Gro2WalStatusV1::Corrupt);
      archive_reads.reset();
    }
  }
  Gro2WalV1 wal(chain,Gro2WalOpenModeV1::RecoverExisting);
  Gro2VerificationWorkspaceV1 workspace;
  for (std::size_t generation=0;generation<=retained;++generation) {
    const auto expected=plan(generation==retained ? 0 : retained,frames-1);
    Gro2RecordV1 observed;
    observe(generation);
    assert(wal.read_plan(expected.fields[0],observed)==Gro2PlanStatusV1::Ready &&
           observed.fields==expected.fields && archive_reads->bytes==length);
    assert(archive_reads->largest_request==
           (generation<retained ? 512*Gro2FrameV1{}.size() : length));
    if (generation>=retained-1) {
      archive_reads->bytes=0;
      archive_reads->corrupt_offset=length-1;
      observed=ready;
      assert(wal.read_plan(expected.fields[0],observed)==Gro2PlanStatusV1::Unavailable &&
             observed.fields==ready.fields && archive_reads->bytes==length);
      assert(wal.append_unknown_if_ready(expected)==Gro2UnknownStatusV1::Unavailable);
      archive_reads->corrupt_offset.reset();
      archive_reads->error_offset=length-1;
      assert(!wal.healthy());
      archive_reads->error_offset.reset();
      archive_reads->bytes=0;
      archive_reads->interrupt_next=true;
      archive_reads->max_read=65521;
      assert(wal.read_plan(expected.fields[0],observed)==Gro2PlanStatusV1::Ready &&
             observed.fields==expected.fields && archive_reads->bytes==length &&
             archive_reads->interrupts==1);
    }
    archive_reads.reset();
  }
  const auto cut=wal.capture_continuation_cut();
  assert(cut && !cut->active.byte_cut);
  assert(wal.append_unknown_if_ready(plan(0,0))==Gro2UnknownStatusV1::Appended);
  assert(wal.append_unknown_if_ready(plan(0,0))==Gro2UnknownStatusV1::AlreadyUnknown);
}

#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
// Closed, synthetic recovery images in a private mkdtemp tree only.
void verify_witnessed_budget(const std::filesystem::path& root,Gro2RecordV1 ready,
                             std::size_t limit) {
  constexpr std::size_t frames=4096,frame_size=Gro2FrameV1{}.size();
  constexpr std::size_t length=frames*frame_size;
  constexpr std::size_t prefix=3987010,kept=(32U*1024*1024-prefix)/length;
  static_assert(kept==17);
  const auto source=root/"packed"/"routes.gro2";
  const auto selector=source.parent_path()/"generations.g2m";
  const auto witness=root/"independent.g2h";
  const auto hash=[](auto bytes) {
    std::array<std::uint8_t,32> digest{};
    assert(gtrader::runtime::plugin_sha256_bytes_v1(bytes,digest));
    return digest;
  };
  const auto retirement=[&] {
    std::vector<std::uint8_t> data;
    data.reserve(41527*2*frame_size);
    const auto emit=[&](const auto& raw) { data.insert(data.end(),raw.begin(),raw.end()); };
    constexpr std::size_t pairs=41527;
    std::uint64_t random=0x7187fda3a28b3c91ULL;
    for (std::size_t i=0;i<pairs;++i) {
      const auto id=10000+i;
      Gro2RecordV1 ready;
      ready.kind=Gro2KindV1::Ready;
      for (std::size_t field=0;field<46;++field) ready.fields[field]=field+1;
      ready.fields[0]=id;
      ready.fields[10]=id;
      ready.fields[11]=1;
      ready.fields[26]=0;
      {
        // Exercise irregular columns without changing plan or admission IDs.
        for (auto field:{1,2,3,4,5,13,14,15,16,17,24,25}) {
          random^=random<<13;
          random^=random>>7;
          random^=random<<17;
          ready.fields[field]=random;
        }
      }
      Gro2RecordV1 unknown;
      unknown.kind=Gro2KindV1::Unknown;
      unknown.fields[0]=id;
      for (const auto& record:{ready,unknown}) {
        const auto encoded=encode_gro2(record);
        assert(encoded);
        emit(*encoded);
      }
    }
    return publish_gro2_packed_genesis_v1(source,data,hash(std::span(data)),frames,witness);
  }();
  assert(retirement && retirement->snapshot.archive.packed_bytes==prefix);
  const auto initial=[&] {
    Gro2WalV1 active(*retirement,Gro2WalOpenModeV1::CreateNew);
    return publish_gro2_continuation_cut_store_v1(gro2_manifest_cut_path_v1(selector,0),active);
  }();
  assert(initial);
  const auto receipt=publish_gro2_continuation_manifest_v1(selector,*retirement,*initial,witness);
  assert(receipt && receipt->witness);
  const auto make_ready=[&](std::size_t index) {
    auto record=ready;
    record.fields[0]=record.fields[10]=1000000+index;
    return record;
  };
  // Build a cold fixture with a G2C1 entry per frame and matching G2H1 tip.
  // This is not a measured append or a crash-durability experiment.
  const auto seed=[&](std::size_t generation) {
    const auto active=gro2_continuation_path_v1(source,generation);
    const auto cuts=gro2_manifest_cut_path_v1(selector,generation);
    std::array<std::uint8_t,232> head{};
    assert(std::filesystem::file_size(active)==0 && std::filesystem::file_size(cuts)==120 &&
           std::filesystem::file_size(witness)==head.size());
    std::ifstream input(witness,std::ios::binary);
    assert(input.read(reinterpret_cast<char*>(head.data()),head.size()));
    input.close();
    auto cut=std::span(head).subspan<80,120>();
    std::ofstream wal(active,std::ios::binary|std::ios::app);
    std::ofstream store(cuts,std::ios::binary|std::ios::app);
    gtrader::runtime::Sha256PrefixV1 digest;
    for (std::size_t i=0;i<frames-1;++i) {
      auto record=make_ready(generation*(frames/2)+i/2);
      if (i%2) {
        const auto id=record.fields[0];
        record=Gro2RecordV1{};
        record.kind=Gro2KindV1::Unknown;
        record.fields[0]=id;
      }
      const auto raw=encode_gro2(record);
      assert(raw && digest.append(*raw));
      wal.write(reinterpret_cast<const char*>(raw->data()),raw->size());
      for (int b=0;b<8;++b) cut[55-b]=static_cast<std::uint8_t>(digest.size()>>(8*b));
      std::array<std::uint8_t,32> sha{};
      assert(digest.snapshot((i+1)*frame_size,sha));
      std::copy(sha.begin(),sha.end(),cut.begin()+56);
      const auto sum=hash(cut.first<88>());
      std::copy(sum.begin(),sum.end(),cut.begin()+88);
      store.write(reinterpret_cast<const char*>(cut.data()),cut.size());
    }
    wal.close();
    store.close();
    assert(wal && store);
    const auto sum=hash(std::span(head).first<200>());
    std::copy(sum.begin(),sum.end(),head.begin()+200);
    std::ofstream output(witness,std::ios::binary|std::ios::trunc);
    output.write(reinterpret_cast<const char*>(head.data()),head.size());
    output.close();
    assert(output);
  };
  Gro2VerificationWorkspaceV1 workspace;
  std::puts("seals,prefix_B,seals_B,scratch_B,rotate_ns,scan_ns,archive_B,last_request_B");
  for (std::size_t n=0;n<=limit;++n) {
    if (n) seed(n-1);
    Gro2ContinuationManifestV1 manifest(*receipt,*retirement);
    const auto selected=manifest.latest();
    assert(selected && selected->chain.sealed.size()==(n ? n-1 : 0));
    std::optional<Gro2ContinuationCutStoreV1> store(selected->store);
    const auto latest=store->latest();
    assert(latest && manifest.witness_matches(*latest));
    Gro2ContinuationWriterV1 writer{*retirement,*latest,
        [&](const auto& cut) { return store->retain(cut); },selected->chain.sealed};
    assert(manifest.bind_writer(writer,*store));
    std::optional<Gro2WalV1> wal(std::move(writer));
    assert(wal->healthy());
    using Clock=std::chrono::steady_clock;
    long long rotate{};
    if (n) {
      const auto record=make_ready(n*(frames/2)-1);
      assert(wal->append_unknown_if_ready(record)==Gro2UnknownStatusV1::Appended);
      const auto full=store->latest();
      assert(full && full->active.byte_cut==length && manifest.witness_matches(*full));
      const auto start=Clock::now();
      const auto seal=seal_gro2_continuation_v1(*store,*wal);
      assert(seal);
      assert(manifest.recover_rotated_writer(store,wal,{},{},&*seal));
      rotate=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();
    }
    const auto empty=store->latest();
    assert(empty && !empty->active.byte_cut && manifest.witness_matches(*empty));
    const auto [base,seals,scratch]=gro2_image_capacities_for_test(*wal);
    assert(base>=prefix && base+seals<=32U*1024*1024 &&
           seals>=std::min(n,kept)*length);
    const auto observe=[&](std::size_t index) {
      struct stat st{};
      assert(::stat(gro2_continuation_path_v1(source,index).c_str(),&st)==0);
      archive_reads=ArchiveReadProbe{st.st_dev,st.st_ino,0};
    };
    if (n) observe(n-1);
    reset_gro2_read_metrics_v1();
    const auto start=Clock::now();
    assert(wal->healthy());
    const auto scan=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start);
    const auto metrics=gro2_read_metrics_v1();
    assert(metrics.witness_checks && metrics.archive_bytes_returned>=prefix+n*length);
    if (n) assert(archive_reads->bytes==length &&
                  archive_reads->largest_request==(n<=kept ? frame_size*512 : length));
    std::printf("%zu,%zu,%zu,%zu,%lld,%lld,%llu,%zu\n",n,base,seals,scratch,rotate,
        static_cast<long long>(scan.count()),
        static_cast<unsigned long long>(metrics.archive_bytes_returned),
        n ? archive_reads->largest_request : 0);
    std::fflush(stdout);
    archive_reads.reset();
    if (n==kept+1) {
      for (auto index:{kept-1,kept}) {
        observe(index);
        archive_reads->corrupt_offset=length-1;
        auto observed=ready;
        assert(wal->read_plan(10000,observed)==Gro2PlanStatusV1::Unavailable &&
               observed.fields==ready.fields && archive_reads->bytes==length);
        assert(wal->append_ready(make_ready(n*frames))==Gro2ReadyStatusV1::Unavailable);
        archive_reads.reset();
        assert(wal->healthy() && manifest.witness_matches(*empty) &&
               std::filesystem::file_size(gro2_continuation_path_v1(source,n))==0);
      }
    }
  }
}
#endif

void verify_active_recovery_batches(const std::filesystem::path& directory,
                                    const Gro2RecordV1& ready) {
  const std::array<std::uint8_t,1> probe{1};
  std::array<std::uint8_t,32> digest;
  if (!gtrader::runtime::plugin_sha256_bytes_v1(probe,digest)) return;
  constexpr auto frame_bytes=Gro2FrameV1{}.size();
  constexpr std::size_t ready_count=66;
  const auto root=directory/"active-recovery-batches";
  assert(std::filesystem::create_directory(root));
  const auto source=root/"source.gro2";
  std::optional<Gro2WriterRetirementV1> retirement;
  {
    Gro2WalV1 original(source);
    assert(original.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    assert(original.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    const auto checkpoint=publish_gro2_prefix_checkpoint_v1(root/"prefix.g2p",original);
    assert(checkpoint);
    const auto archive=publish_gro2_segment_archive_v1(root/"archive",128,*checkpoint,original);
    assert(archive);
    const auto split=publish_gro2_split_snapshot_v1(root/"tail.gro2",*archive,original);
    assert(split);
    retirement=retire_gro2_writer_v1(*split,original);
    assert(retirement);
  }
  const auto last_plan=ready.fields[0]+ready_count;
  std::optional<Gro2ContinuationCutV1> cut;
  {
    Gro2WalV1 active(*retirement,Gro2WalOpenModeV1::CreateNew);
    for (std::size_t i=1;i<=ready_count;++i) {
      auto next=ready;
      next.fields[0]+=i;
      next.fields[10]+=i;
      assert(active.append_ready(next)==Gro2ReadyStatusV1::Appended);
    }
    assert(active.append_unknown(last_plan)==Gro2UnknownStatusV1::Appended);
    cut=active.capture_continuation_cut();
    assert(cut && cut->logical_base==2*frame_bytes &&
           cut->active.byte_cut==(ready_count+1)*frame_bytes);
  }
  struct stat active_file{};
  assert(::stat(gro2_continuation_path_v1(source,0).c_str(),&active_file)==0);
  archive_reads=ArchiveReadProbe{active_file.st_dev,active_file.st_ino,0};
  Gro2WalV1 recovered(*retirement,*cut);
  // Two reads during replay and two reads during post-sync exact verification.
  assert(archive_reads->calls==4 && archive_reads->bytes==2*(ready_count+1)*frame_bytes);
  archive_reads.reset();
  const auto evidence=recovered.capture_unknown(last_plan);
  assert(evidence && evidence->path==source &&
         evidence->ready_offset==(ready_count+1)*frame_bytes &&
         evidence->unknown_offset==(ready_count+2)*frame_bytes &&
         evidence->unknown.fields[0]==last_plan);
}

} // namespace

int main(int argc,char** argv) {
  char directory[]="/tmp/gtrader-gro2-wal-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"routes.gro2";
  Gro2RecordV1 ready;
  ready.kind=Gro2KindV1::Ready;
  for (std::size_t i=0;i<46;++i) ready.fields[i]=i+1;
  ready.fields[11]=1;
  ready.fields[26]=0;
  if (argc==2 && (std::string_view(argv[1])=="witness-budget" ||
                  std::string_view(argv[1])=="witness-budget-long")) {
    bool supported=false;
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
    const std::array<std::uint8_t,1> probe{1};
    std::array<std::uint8_t,32> digest;
    supported=gtrader::runtime::plugin_sha256_bytes_v1(probe,digest);
    if (supported) verify_witnessed_budget(directory,ready,
        std::string_view(argv[1])=="witness-budget" ? 18 : 128);
#endif
    std::filesystem::remove_all(directory);
    return supported ? 0 : 77;
  }
  if (argc==2 && std::string_view(argv[1])=="active-reads") {
    const std::array<std::uint8_t,1> probe{1};
    std::array<std::uint8_t,32> digest;
    const bool supported=gtrader::runtime::plugin_sha256_bytes_v1(probe,digest);
    if (supported) verify_active_reads(directory,ready);
    std::filesystem::remove_all(directory);
    return supported ? 0 : 77;
  }
  if (argc==2 && std::string_view(argv[1])=="retained-seal-budget") {
    const std::array<std::uint8_t,1> probe{1};
    std::array<std::uint8_t,32> digest;
    const bool supported=gtrader::runtime::plugin_sha256_bytes_v1(probe,digest);
    if (supported) verify_retained_seal_budget(directory,ready);
    std::filesystem::remove_all(directory);
    return supported ? 0 : 77;
  }
  if (argc==2 && std::string_view(argv[1])=="loaded-rotation-crash") {
    verify_loaded_rotation_crash(directory,ready,false);
    const auto packed=std::filesystem::path(directory)/"second";
    assert(std::filesystem::create_directory(packed));
    verify_loaded_rotation_crash(packed,ready,true);
    for (const bool replica:{false,true}) {
      const auto path=std::filesystem::path(directory)/(replica ? "replica" : "source");
      assert(std::filesystem::create_directory(path));
      verify_loaded_rotation_crash(path,ready,true,true,replica);
    }
    std::filesystem::remove_all(directory);
    return 0;
  }
  int sync_callback_calls=0;
  const auto sync_callback_path=
      std::filesystem::path(directory)/"sync-callback.gro2";
  {
    Gro2WalV1 wal(sync_callback_path,Gro2WalOpenModeV1::CreateIfMissing,
        [&](int fd) {
          ++sync_callback_calls;
          return ::fsync(fd);
        });
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    assert((sync_callback_calls==1) &&
           "one Ready append invokes the sync callback once");
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    assert((sync_callback_calls==2) &&
           "one Unknown append adds one sync callback invocation");
  }
  {
    Gro2WalV1 wal(path);
    assert(wal.healthy());
    assert(wal.read_stats().complete_frames_read==0);
    assert(wal.plan_status(ready.fields[0])==Gro2PlanStatusV1::Missing);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto first_stats=wal.read_stats();
    assert(first_stats.complete_frames_read>=1);
    assert(first_stats.bytes_read>=Gro2FrameV1{}.size());
    assert(first_stats.pread_calls>=1);
    assert(wal.plan_status(ready.fields[0])==Gro2PlanStatusV1::Ready);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Replay);
    assert(wal.unknown(ready.fields[0])==false);
    {
      std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
      assert(file);
      file.seekg(80);
      char original{};
      file.get(original);
      assert(file);
      file.seekp(80);
      file.put(static_cast<char>(original^1));
      file.flush();
      assert(file && !wal.healthy() && !wal.ready(ready.fields[0]));
      assert(wal.plan_status(ready.fields[0])==Gro2PlanStatusV1::Unavailable);
      assert(wal.plan_status(ready.fields[0]+1)==Gro2PlanStatusV1::Unavailable);
      assert(wal.append_unknown(ready.fields[0])==
             Gro2UnknownStatusV1::Unavailable);
      file.seekp(80);
      file.put(original);
      file.flush();
      assert(file && wal.healthy());
    }
    Gro2WalV1 busy(path,Gro2WalOpenModeV1::RecoverExisting);
    assert(busy.status()==Gro2WalStatusV1::WriterBusy);
    assert(busy.plan_status(ready.fields[0])==Gro2PlanStatusV1::Unavailable);
    auto conflicting=ready;
    conflicting.fields[12]++;
    assert(wal.append_ready(conflicting)==Gro2ReadyStatusV1::Conflict);
    conflicting=ready;
    conflicting.fields[0]++;
    assert(wal.append_ready(conflicting)==Gro2ReadyStatusV1::Conflict);
    assert(wal.append_unknown(ready.fields[0])==
           Gro2UnknownStatusV1::Appended);
    assert(wal.append_unknown(ready.fields[0])==
           Gro2UnknownStatusV1::AlreadyUnknown);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::AlreadyUnknown);
    assert(wal.unknown(ready.fields[0])==true);
    assert(wal.append_ready(conflicting)==Gro2ReadyStatusV1::Conflict);
  }
  {
    Gro2WalV1 recovered(path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.unknown(ready.fields[0])==true);
    assert(recovered.plan_status(ready.fields[0])==Gro2PlanStatusV1::Unknown);
    assert(recovered.ready(ready.fields[0])->fields==ready.fields);
    assert(recovered.append_unknown(ready.fields[0])==
           Gro2UnknownStatusV1::AlreadyUnknown);
    assert(recovered.append_ready(ready)==Gro2ReadyStatusV1::AlreadyUnknown);
    auto conflicting=ready;
    ++conflicting.fields[0];
    assert(recovered.append_ready(conflicting)==Gro2ReadyStatusV1::Conflict);
  }
  {
    // Cover both the admission lookup and the allocations made while the
    // original writer lock is held during recovery.
    bool reached_success=false;
    for (std::size_t allocation=0;allocation<32;++allocation) {
      auto recovery_path=path;
      allocations_before_rejection=allocation;
      reject_next_allocation=true;
      {
        Gro2WalV1 reopened(std::move(recovery_path),Gro2WalOpenModeV1::RecoverExisting);
        const auto injected=!reject_next_allocation;
        reject_next_allocation=false;
        allocations_before_rejection=0;
        if (!injected) {
          assert(reopened.healthy());
          reached_success=true;
          break;
        }
        assert(reopened.status()==Gro2WalStatusV1::IoError);
      }
      Gro2WalV1 retry(path,Gro2WalOpenModeV1::RecoverExisting);
      assert(retry.healthy() && retry.unknown(ready.fields[0])==true);
    }
    assert(reached_success);
  }
  {
    const auto prewrite_path=std::filesystem::path(directory)/"canonical-prefix-before-write.gro2";
    std::size_t writes{},syncs{};
    Gro2WalV1 wal(prewrite_path,Gro2WalOpenModeV1::CreateNew,
        [&](int fd) { ++syncs; return ::fsync(fd); },
        [&](int fd,const void* data,std::size_t size) {
          ++writes;
          return ::write(fd,data,size);
        });
    auto next=ready;
    ++next.fields[0];
    ++next.fields[10];
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
    assert(wal.append_ready(next)==Gro2ReadyStatusV1::Appended);
    const auto previous_writes=writes;
    const auto previous_syncs=syncs;
    const auto previous_size=std::filesystem::file_size(prewrite_path);
    auto changed=ready;
    ++changed.fields[12];
    const auto canonical=encode_gro2(changed);
    assert(canonical && decode_gro2(*canonical));
    {
      std::fstream file(prewrite_path,std::ios::binary|std::ios::in|std::ios::out);
      file.write(reinterpret_cast<const char*>(canonical->data()),canonical->size());
      file.flush();
      assert(file);
    }

    auto fresh=next;
    ++fresh.fields[0];
    ++fresh.fields[10];
    auto conflict=next;
    ++conflict.fields[12];
    assert(wal.append_ready(fresh)==Gro2ReadyStatusV1::Unavailable);
    assert(wal.append_ready(next)==Gro2ReadyStatusV1::Unavailable);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Unavailable);
    assert(wal.append_ready(conflict)==Gro2ReadyStatusV1::Unavailable);
    assert(wal.append_unknown(next.fields[0])==Gro2UnknownStatusV1::Unavailable);
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Unavailable);
    assert(wal.append_unknown(fresh.fields[0])==Gro2UnknownStatusV1::Unavailable);
    assert(writes==previous_writes && syncs==previous_syncs &&
           std::filesystem::file_size(prewrite_path)==previous_size);
  }
  for (const auto kind:{Gro2KindV1::Ready,Gro2KindV1::Unknown}) {
    const bool unknown=kind==Gro2KindV1::Unknown;
    const auto failed_append_path=std::filesystem::path(directory)/
        (unknown ? "unknown-allocation-failed.gro2" : "ready-allocation-failed.gro2");
    bool reject_allocation=false;
    {
      Gro2WalV1 wal(failed_append_path,Gro2WalOpenModeV1::CreateNew,[&](int fd) {
        const auto result=::fsync(fd);
        if (result==0 && reject_allocation) reject_next_allocation=true;
        return result;
      });
      if (unknown) assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
      reject_allocation=true;
      if (unknown) {
        assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::IoError);
      } else {
        assert(wal.append_ready(ready)==Gro2ReadyStatusV1::IoError);
      }
      assert(!reject_next_allocation && !wal.healthy() && !wal.ready(ready.fields[0]));
    }
    Gro2WalV1 recovered(failed_append_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.healthy());
    if (unknown) {
      assert(recovered.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::AlreadyUnknown);
      const auto evidence=recovered.capture_unknown(ready.fields[0]);
      assert(evidence && evidence->ready_offset==0 &&
             evidence->unknown_offset==Gro2FrameV1{}.size());
    } else {
      assert(recovered.append_ready(ready)==Gro2ReadyStatusV1::Replay);
    }
  }
  const auto promoted_path=std::filesystem::path(directory)/"promoted.gro2";
  auto promoted=ready;
  promoted.version=kGro2PromotedProofVersion;
  promoted.fields[26]=1;
  promoted.fields[46]=31;
  promoted.fields[47]=0x12345678;
  {
    Gro2WalV1 wal(promoted_path);
    assert(wal.append_ready(promoted)==Gro2ReadyStatusV1::Appended);
    assert(wal.ready(promoted.fields[0])->fields[47]==promoted.fields[47]);
  }
  {
    Gro2WalV1 recovered(promoted_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() &&
        recovered.ready(promoted.fields[0])->version==
            kGro2PromotedProofVersion &&
        recovered.ready(promoted.fields[0])->fields[47]==promoted.fields[47]);
  }
  const auto common_path=std::filesystem::path(directory)/"common.gro2";
  auto common=promoted;
  common.version=kGro2CommonPluginProofVersion;
  common.fields[47]=0x87654321;
  {
    Gro2WalV1 wal(common_path);
    assert(wal.append_ready(common)==Gro2ReadyStatusV1::Appended);
    assert(wal.has_ready_version(kGro2CommonPluginProofVersion)==true);
    assert(wal.has_ready_version(kGro2PromotedProofVersion)==false);
  }
  {
    Gro2WalV1 recovered(common_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() &&
        recovered.ready(common.fields[0])->version==
            kGro2CommonPluginProofVersion &&
        recovered.ready(common.fields[0])->fields[47]==common.fields[47] &&
        recovered.has_ready_version(kGro2CommonPluginProofVersion)==true &&
        recovered.has_ready_version(kGro2PromotedProofVersion)==false);
  }
  const auto corrupt_path=std::filesystem::path(directory)/"corrupt.gro2";
  std::filesystem::copy_file(path,corrupt_path);
  {
    std::fstream file(corrupt_path,std::ios::binary|std::ios::in|
                                     std::ios::out);
    assert(file);
    file.seekg(80);
    char byte{};
    file.get(byte);
    assert(file);
    file.seekp(80);
    file.put(static_cast<char>(byte^1));
    file.flush();
    assert(file);
  }
  {
    Gro2WalV1 corrupt(corrupt_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(corrupt.status()==Gro2WalStatusV1::Corrupt);
  }
  {
    const auto unordered_path=std::filesystem::path(directory)/"unordered-tokens.gro2";
    auto high=ready,low=ready;
    high.fields[10]=100;
    ++low.fields[0];
    low.fields[10]=20;
    const auto verify_duplicate_tokens=[&](Gro2WalV1& wal) {
      for (auto record:{low,high}) {
        record.fields[0]=low.fields[0]+1;
        assert(wal.append_ready(record)==Gro2ReadyStatusV1::Conflict);
      }
    };
    {
      Gro2WalV1 wal(unordered_path);
      assert(wal.append_ready(high)==Gro2ReadyStatusV1::Appended);
      auto stale=high;
      ++stale.fields[10];
      assert(wal.append_unknown_if_ready(stale)==Gro2UnknownStatusV1::Unavailable);
      stale=high;
      ++stale.version;
      assert(wal.append_unknown_if_ready(stale)==Gro2UnknownStatusV1::Unavailable);
      stale=high;
      stale.kind=Gro2KindV1::Unknown;
      assert(wal.append_unknown_if_ready(stale)==Gro2UnknownStatusV1::Unavailable);
      assert(wal.plan_status(high.fields[0])==Gro2PlanStatusV1::Ready);
      assert(wal.append_unknown_if_ready(high)==Gro2UnknownStatusV1::Appended);
      assert(wal.append_unknown_if_ready(high)==Gro2UnknownStatusV1::AlreadyUnknown);
      assert(wal.append_ready(low)==Gro2ReadyStatusV1::Appended);
      verify_duplicate_tokens(wal);
    }
    auto middle=ready;
    middle.fields[0]=low.fields[0]+2;
    middle.fields[10]=55;
    auto duplicate_middle=middle;
    ++duplicate_middle.fields[0];
    {
      Gro2WalV1 recovered(unordered_path,Gro2WalOpenModeV1::RecoverExisting);
      assert(recovered.healthy());
      assert(recovered.append_ready(middle)==Gro2ReadyStatusV1::Appended);
      assert(recovered.append_unknown(middle.fields[0])==Gro2UnknownStatusV1::Appended);
      verify_duplicate_tokens(recovered);
      assert(recovered.append_ready(duplicate_middle)==Gro2ReadyStatusV1::Conflict);
    }
    Gro2WalV1 reopened(unordered_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(reopened.healthy());
    verify_duplicate_tokens(reopened);
    assert(reopened.append_ready(duplicate_middle)==Gro2ReadyStatusV1::Conflict);
  }
  for (const bool after_unknown:{false,true}) {
    const auto duplicate_path=std::filesystem::path(directory)/
        (after_unknown ? "duplicate-after-unknown.gro2" : "duplicate.gro2");
    auto duplicate=ready;
    duplicate.fields[0]++;
    const auto first=encode_gro2(ready);
    const auto second=encode_gro2(duplicate);
    assert(first && second);
    {
      std::ofstream file(duplicate_path,std::ios::binary);
      file.write(reinterpret_cast<const char*>(first->data()),first->size());
      if (after_unknown) {
        Gro2RecordV1 unknown;
        unknown.kind=Gro2KindV1::Unknown;
        unknown.fields[0]=ready.fields[0];
        const auto frame=encode_gro2(unknown);
        assert(frame);
        file.write(reinterpret_cast<const char*>(frame->data()),frame->size());
      }
      file.write(reinterpret_cast<const char*>(second->data()),second->size());
      assert(file);
    }
    Gro2WalV1 reopened(duplicate_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(reopened.status()==Gro2WalStatusV1::Corrupt);
  }
  const auto orphan_path=std::filesystem::path(directory)/"orphan.gro2";
  {
    Gro2RecordV1 unknown;
    unknown.kind=Gro2KindV1::Unknown;
    unknown.fields[0]=ready.fields[0];
    const auto frame=encode_gro2(unknown);
    assert(frame);
    std::ofstream file(orphan_path,std::ios::binary);
    file.write(reinterpret_cast<const char*>(frame->data()),frame->size());
    assert(file);
  }
  {
    Gro2WalV1 orphan(orphan_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(orphan.status()==Gro2WalStatusV1::Corrupt);
  }
  const auto replacement_path=std::filesystem::path(directory)/"replace.gro2";
  {
    Gro2WalV1 wal(replacement_path);
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    const auto old_path=std::filesystem::path(directory)/"old.gro2";
    std::filesystem::rename(replacement_path,old_path);
    std::filesystem::copy_file(old_path,replacement_path);
    assert(!wal.path_identity_matches());
    assert(wal.append_unknown(ready.fields[0])==
           Gro2UnknownStatusV1::Unavailable);
  }
  {
    std::ofstream tail(path,std::ios::binary|std::ios::app);
    tail.write("GRO",3);
  }
  const auto uncertain_size=std::filesystem::file_size(path);
  {
    Gro2WalV1 uncertain(path,Gro2WalOpenModeV1::RecoverExisting);
    assert(uncertain.status()==Gro2WalStatusV1::UncertainTail);
    assert(!uncertain.unknown(ready.fields[0]));
  }
  assert(std::filesystem::file_size(path)==uncertain_size);
  const auto short_path=std::filesystem::path(directory)/"short.gro2";
  bool fail_write=false;
  bool first_partial=true;
  {
    Gro2WalV1 wal(short_path,Gro2WalOpenModeV1::CreateIfMissing,{},
        [&](int fd,const void* data,std::size_t size)->ssize_t {
          if (!fail_write) return ::write(fd,data,size);
          if (first_partial) {
            first_partial=false;
            return ::write(fd,data,3);
          }
          errno=ENOSPC;
          return -1;
        });
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    fail_write=true;
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::IoError);
    assert(!wal.healthy() && !wal.unknown(ready.fields[0]));
  }
  const auto short_size=std::filesystem::file_size(short_path);
  assert(short_size==Gro2FrameV1{}.size()+3);
  {
    Gro2WalV1 recovered(short_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.status()==Gro2WalStatusV1::UncertainTail);
  }
  assert(std::filesystem::file_size(short_path)==short_size);
  const auto sync_path=std::filesystem::path(directory)/"sync.gro2";
  bool fail_sync=false;
  {
    Gro2WalV1 wal(sync_path,Gro2WalOpenModeV1::CreateIfMissing,
        [&](int fd) {
          if (fail_sync) { errno=EIO; return -1; }
          return ::fsync(fd);
        });
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    fail_sync=true;
    assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::IoError);
    assert(!wal.healthy());
  }
  {
    Gro2WalV1 recovered(sync_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.unknown(ready.fields[0])==true);
    assert(recovered.append_unknown(ready.fields[0])==
           Gro2UnknownStatusV1::AlreadyUnknown);
  }
  for (const auto append_kind:{Gro2KindV1::Ready,Gro2KindV1::Unknown}) {
    const auto prefix_path=std::filesystem::path(directory)/
        (append_kind==Gro2KindV1::Ready ? "prefix-before-ready.gro2" :
                                          "prefix-before-unknown.gro2");
    bool invalidate_prefix=false;
    {
      Gro2WalV1 wal(prefix_path,Gro2WalOpenModeV1::CreateIfMissing,[&](int fd) {
        if (invalidate_prefix) {
          constexpr off_t position=80;
          std::uint8_t byte{};
          assert(::pread(fd,&byte,1,position)==1);
          byte^=1U;
          assert(::pwrite(fd,&byte,1,position)==1);
        }
        return ::fsync(fd);
      });
      assert(wal.append_ready(ready)==Gro2ReadyStatusV1::Appended);
      invalidate_prefix=true;
      if (append_kind==Gro2KindV1::Ready) {
        auto another=ready;
        ++another.fields[0];
        ++another.fields[10];
        assert(wal.append_ready(another)==Gro2ReadyStatusV1::IoError);
      } else {
        assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::IoError);
      }
      assert(wal.status()==Gro2WalStatusV1::IoError && !wal.healthy());
      assert(!wal.ready(ready.fields[0]) && !wal.unknown(ready.fields[0]));
    }
    // Preserve the durable bytes for reconciliation rather than repairing them.
    assert(std::filesystem::file_size(prefix_path)==2*Gro2FrameV1{}.size());
    Gro2WalV1 reopened(prefix_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(reopened.status()==Gro2WalStatusV1::Corrupt);
  }
  {
    constexpr auto frame_bytes=Gro2FrameV1{}.size();
    constexpr std::size_t boundary=64,ready_count=130;
    constexpr auto journal_size=(ready_count+2)*frame_bytes;
    const auto multi_block_path=std::filesystem::path(directory)/"multi-block.gro2";
    auto boundary_ready=ready;
    boundary_ready.fields[0]+=boundary;
    boundary_ready.fields[10]+=boundary;
    bool change_old_ready=false;
    auto replacement=boundary_ready;
    ++replacement.fields[12];
    const auto encoded_replacement=encode_gro2(replacement);
    assert(encoded_replacement && decode_gro2(*encoded_replacement));
    const auto verify_offsets=[&](const Gro2WalV1& wal) {
      const auto first=wal.capture_unknown(ready.fields[0]);
      const auto later=wal.capture_unknown(boundary_ready.fields[0]);
      assert(first && first->ready_offset==0 &&
             first->unknown_offset==ready_count*frame_bytes);
      assert(later && later->ready.fields==boundary_ready.fields &&
             later->ready_offset==boundary*frame_bytes &&
             later->unknown_offset==(ready_count+1)*frame_bytes &&
             later->unknown.fields[0]==boundary_ready.fields[0]);
    };
    {
      Gro2WalV1 wal(multi_block_path);
      for (std::size_t i=0;i<ready_count;++i) {
        auto record=ready;
        record.fields[0]+=i;
        record.fields[10]+=i;
        assert(wal.append_ready(record)==Gro2ReadyStatusV1::Appended);
      }
      assert(wal.append_unknown(ready.fields[0])==Gro2UnknownStatusV1::Appended);
      assert(wal.append_unknown(boundary_ready.fields[0])==Gro2UnknownStatusV1::Appended);
      verify_offsets(wal);
    }
    struct stat source{};
    assert(::stat(multi_block_path.c_str(),&source)==0 &&
           source.st_size==static_cast<off_t>(journal_size));
    {
      archive_reads=ArchiveReadProbe{source.st_dev,source.st_ino,0};
      archive_reads->max_read=4*frame_bytes+37;
      archive_reads->interrupt_next=true;
      Gro2WalV1 short_reads(multi_block_path,Gro2WalOpenModeV1::RecoverExisting);
      assert(archive_reads->bytes==journal_size && archive_reads->interrupts==1 &&
             archive_reads->calls>3);
      archive_reads.reset();
      archive_reads=ArchiveReadProbe{source.st_dev,source.st_ino,0};
      archive_reads->corrupt_after_bytes=journal_size;
      archive_reads->corrupt_offset=journal_size-1;
      assert(short_reads.healthy() && !short_reads.healthy());
      assert(archive_reads->bytes==2*journal_size);
      archive_reads.reset();
      assert(short_reads.healthy());
      verify_offsets(short_reads);
    }
    const auto fd=::open(multi_block_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(fd>=0);
    // Preserve the diagnostic for a complete corrupt frame before a later
    // I/O error in the same physical batch.
    std::uint8_t first_byte{};
    assert(::pread(fd,&first_byte,1,16)==1);
    for (const bool corrupt_first:{false,true}) {
      if (corrupt_first) {
        const auto changed=static_cast<std::uint8_t>(first_byte^1U);
        assert(::pwrite(fd,&changed,1,16)==1);
      }
      archive_reads=ArchiveReadProbe{source.st_dev,source.st_ino,0};
      archive_reads->error_offset=2*frame_bytes+7;
      const Gro2WalV1 unreadable(multi_block_path,Gro2WalOpenModeV1::RecoverExisting);
      assert(unreadable.status()==(corrupt_first ? Gro2WalStatusV1::Corrupt :
                                                 Gro2WalStatusV1::IoError));
      archive_reads.reset();
    }
    assert(::pwrite(fd,&first_byte,1,16)==1);
    for (const auto frame:{boundary,ready_count+1}) {
      const auto offset=static_cast<off_t>(frame*frame_bytes+16);
      std::uint8_t byte{};
      assert(::pread(fd,&byte,1,offset)==1);
      const auto corrupted=static_cast<std::uint8_t>(byte^1U);
      assert(::pwrite(fd,&corrupted,1,offset)==1);
      {
        Gro2WalV1 damaged(multi_block_path,Gro2WalOpenModeV1::RecoverExisting);
        assert(damaged.status()==Gro2WalStatusV1::Corrupt && !damaged.ready(ready.fields[0]));
      }
      assert(::pwrite(fd,&byte,1,offset)==1 &&
             std::filesystem::file_size(multi_block_path)==journal_size);
    }
    assert(::close(fd)==0);
    archive_reads=ArchiveReadProbe{source.st_dev,source.st_ino,0};
    Gro2WalV1 reopened(multi_block_path,Gro2WalOpenModeV1::RecoverExisting,
        [&](int descriptor) {
          if (change_old_ready) {
            // Change an old frame as the new Unknown is synced. Its CRC
            // and the file size remain valid for the appended journal.
            const auto bytes=encoded_replacement->size();
            assert(::pwrite(descriptor,encoded_replacement->data(),bytes,
                            static_cast<off_t>(boundary*frame_bytes))==
                   static_cast<ssize_t>(bytes));
          }
          return ::fsync(descriptor);
        });
    assert(archive_reads->bytes==journal_size && archive_reads->calls==3);
    archive_reads.reset();
    verify_offsets(reopened);
    change_old_ready=true;
    assert(reopened.append_unknown(ready.fields[0]+1)==Gro2UnknownStatusV1::IoError);
    assert(!reopened.healthy() && !reopened.unknown(ready.fields[0]+1));
    assert(std::filesystem::file_size(multi_block_path)==(ready_count+3)*frame_bytes);
  }
  const auto changed_path=std::filesystem::path(directory)/"changed.gro2";
  {
    Gro2WalV1 wal(changed_path,Gro2WalOpenModeV1::CreateIfMissing,{},
        [](int fd,const void* data,std::size_t size)->ssize_t {
          assert(size==Gro2FrameV1{}.size());
          std::array<std::uint8_t,404> changed{};
          const auto* bytes=static_cast<const std::uint8_t*>(data);
          for (std::size_t i=0;i<size;++i) changed[i]=bytes[i];
          changed[80]^=1;
          return ::write(fd,changed.data(),size);
        });
    assert(wal.append_ready(ready)==Gro2ReadyStatusV1::IoError);
    assert(!wal.healthy() && !wal.ready(ready.fields[0]));
  }
  {
    Gro2WalV1 recovered(changed_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.status()==Gro2WalStatusV1::Corrupt);
  }
  const auto mixed_path=std::filesystem::path(directory)/"mixed.gro2";
  auto bound=ready;
  bound.version=2;
  bound.fields[0]=2;
  bound.fields[10]=20;
  bound.fields[46]=31;
  {
    Gro2WalV1 mixed(mixed_path);
    assert(mixed.append_ready(ready)==Gro2ReadyStatusV1::Appended);
    assert(mixed.append_unknown(ready.fields[0])==
           Gro2UnknownStatusV1::Appended);
    assert(mixed.append_ready(bound)==Gro2ReadyStatusV1::Appended);
    assert(mixed.append_ready(bound)==Gro2ReadyStatusV1::Replay);
    auto changed_session=bound;
    changed_session.fields[46]=32;
    assert(mixed.append_ready(changed_session)==
           Gro2ReadyStatusV1::Conflict);
    assert(mixed.append_unknown(bound.fields[0])==
           Gro2UnknownStatusV1::Appended);
  }
  {
    Gro2WalV1 mixed(mixed_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(mixed.healthy() && mixed.unknown(ready.fields[0])==true &&
           mixed.unknown(bound.fields[0])==true);
    const auto restored=mixed.ready(bound.fields[0]);
    assert(restored && restored->version==2 &&
           restored->fields[46]==31);
  }
  const auto causal_path=std::filesystem::path(directory)/"causal.gro2";
  auto causal=bound;
  causal.version=3;
  causal.fields[0]=3;
  causal.fields[10]=30;
  {
    Gro2WalV1 wal(causal_path);
    assert(wal.append_ready(causal)==Gro2ReadyStatusV1::Appended);
    assert(wal.append_ready(causal)==Gro2ReadyStatusV1::Replay);
    assert(wal.append_unknown(causal.fields[0])==
           Gro2UnknownStatusV1::Appended);
  }
  {
    Gro2WalV1 recovered(causal_path,Gro2WalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.unknown(causal.fields[0])==true);
    const auto restored=recovered.ready(causal.fields[0]);
    assert(restored && restored->version==3 &&
           restored->fields==causal.fields);
  }
  const auto wrong_unknown_path=
      std::filesystem::path(directory)/"wrong-version-unknown.gro2";
  {
    Gro2RecordV1 old_unknown;
    old_unknown.kind=Gro2KindV1::Unknown;
    old_unknown.fields[0]=bound.fields[0];
    const auto ready_frame=encode_gro2(bound);
    const auto unknown_frame=encode_gro2(old_unknown);
    assert(ready_frame && unknown_frame);
    std::ofstream file(wrong_unknown_path,std::ios::binary);
    file.write(reinterpret_cast<const char*>(ready_frame->data()),
               ready_frame->size());
    file.write(reinterpret_cast<const char*>(unknown_frame->data()),
               unknown_frame->size());
    assert(file);
  }
  {
    Gro2WalV1 invalid(wrong_unknown_path,
                      Gro2WalOpenModeV1::RecoverExisting);
    assert(invalid.status()==Gro2WalStatusV1::Corrupt);
  }
  verify_prefix_checkpoint(directory,ready);
  verify_segment_archive(directory,ready);
  verify_packed_genesis(directory,ready);
  verify_packed_retention_fault(directory,ready);
  verify_storage_witness(directory,ready);
  verify_split_history(directory,ready);
  verify_writer_retirement(directory,ready);
  verify_unreturned_retirement(directory,ready);
  verify_partial_retirement(directory,ready);
  verify_long_legacy_writer_name(directory,ready);
  verify_mutable_continuation(directory,ready);
  verify_mutable_continuation_faults(directory,ready);
  verify_durable_cut_store(directory,ready);
  verify_continuation_rotation(directory,ready);
  verify_continuation_rotation(directory,ready,1);
  verify_continuation_rotation(directory,ready,64);
  verify_frozen_suffix_geometry(directory,ready);
  verify_active_recovery_batches(directory,ready);
  std::filesystem::remove_all(directory);
}

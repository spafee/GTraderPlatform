#pragma once
#include <gtrader/execution_projection/counter_checkpoint_v1.hpp>
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <gtrader/runtime/verified_file_cut_v1.hpp>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <fstream>
#endif

namespace gtrader::execution_projection::counter {
// Construct one pool per process and share it with all controllers/readers.
// Admissions are cold-path checks, not OS resource reservations.
class CounterResourcesV1 {
  using Pool=MemoryBusinessGroupV1::Replay::BudgetPool;
  using Path=std::filesystem::path;
  using File=runtime::VerifiedFileCutV1;
  using Key=std::pair<U,U>;
  struct Source {
    File file;
    int fd{-1};
    ~Source() { if (fd>=0) ::close(fd); }
  };
  struct Storage {
    explicit Storage(U bytes):capacity(bytes),left(bytes){}
    const U capacity;
    std::atomic<U> left;
    std::mutex mutex;
    std::map<Key,std::shared_ptr<Source>> files;
    U retained{};
  };
  // Storage reservations survive copies of the lease. At handoff the file
  // charge leaves this deleter and moves to the shared retention ledger.
  struct Reservation {
    std::shared_ptr<Storage> pool;
    U remaining,source_limit;
    void operator()(const void*) const noexcept { pool->left.fetch_add(remaining); }
  };
  U memory_capacity_;
  Pool memory_;
  std::shared_ptr<Storage> disk_;
public:
  struct Plan {
    U segments,segment_bytes,queue_rows,route_bytes,index_entry_bytes;
    CounterCheckpointV1::Budget checkpoint;
  };
  struct Lease {
    std::shared_ptr<const void> working,storage;
    U owner_bytes{},memory_bytes{},disk_bytes{};
    explicit operator bool() const {return working && storage;}
  };
  struct Limits { U rss_ceiling,disk_floor; };
  struct Observation { U rss_bytes{},disk_available{}; };
  class Custody {
    friend class CounterResourcesV1;
    std::weak_ptr<Source> source_;
  public:
    explicit operator bool() const noexcept { return !source_.expired(); }
  };
  explicit CounterResourcesV1(U ram,U disk)
      :memory_capacity_(ram),memory_(ram),disk_(std::make_shared<Storage>(disk)){}
  const Pool& readers() const {return memory_;}
  U storage_left() const {return disk_->left.load();}
  // Sample the current resident set. Disk observations use the
  // archive's filesystem and the free bytes available to this user.
  [[nodiscard]] static std::optional<Observation> observe(const Path& directory) try {
    if (runtime::HotPathIoScopeV1::active() || directory.empty() ||
        directory.native().find('\0')!=std::string::npos) return {};
    std::error_code error;
    if (!std::filesystem::is_directory(directory,error)) return {};
    const auto disk=std::filesystem::space(directory,error);
    if (error || disk.available==UINTMAX_MAX) return {};
    U rss{};
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count=MACH_TASK_BASIC_INFO_COUNT;
    if (::task_info(mach_task_self(),MACH_TASK_BASIC_INFO,
        reinterpret_cast<task_info_t>(&info),&count)!=KERN_SUCCESS) return {};
    rss=info.resident_size;
#elif defined(__linux__)
    const auto page=::sysconf(_SC_PAGESIZE);
    U total{},resident{};
    std::ifstream statm("/proc/self/statm");
    if (page<=0 || !(statm>>total>>resident) || resident>UINT64_MAX/U(page)) return {};
    rss=resident*U(page);
#endif
    if (!rss) return {};
    return Observation{rss,disk.available};
  } catch (...) { return {}; }

  // Keep this lease through the last asynchronous use. The disk allocation
  // covers a native source, one interval or final tail and three images.
  [[nodiscard]] Lease admit(const Plan& p) const { return reserve(p,nullptr,{}); }
  [[nodiscard]] Lease admit(const Plan& p,const Path& directory,Limits limits,
                           Observation& observed) const {
    observed={};
    const auto sample=observe(directory);
    if (!sample) return {};
    observed=*sample;
    return reserve(p,&observed,limits);
  }
  // The independent cut must cover the entire immutable file. A restart
  // re-registers existing sources from trusted inventory before new work.
  [[nodiscard]] Custody retain(const Path& path,const File& file) const {
    return keep(nullptr,path,file);
  }
  [[nodiscard]] Custody retain(const Lease& lease,const Path& path,const File& file) const {
    if (!lease || runtime::HotPathIoScopeV1::active()) return {};
    auto* charge=std::get_deleter<Reservation>(lease.storage);
    if (!charge || charge->pool!=disk_) return {};
    return keep(charge,path,file);
  }
  // Custody does not grant permission to delete. Observe unlink of the
  // original inode, not ENOENT on a path that may have been renamed.
  [[nodiscard]] bool release(const Custody& custody) const {
    if (runtime::HotPathIoScopeV1::active()) return false;
    std::lock_guard guard(disk_->mutex);
    auto source=custody.source_.lock();
    if (!source) return false;
    const auto& file=source->file;
    const auto it=disk_->files.find({file.device,file.inode});
    struct stat st{};
    if (it==disk_->files.end() || it->second!=source ||
        ::fstat(source->fd,&st)!=0 || st.st_nlink!=0) return false;
    const auto bytes=file.file_size;
    disk_->files.erase(it);
    source.reset();
    disk_->retained-=bytes;
    disk_->left.fetch_add(bytes);
    return true;
  }
private:
  Lease reserve(const Plan& p,const Observation* sample,Limits limits) const {
    const auto& c=p.checkpoint;
    if (runtime::HotPathIoScopeV1::active() || !p.segment_bytes || !p.segments ||
        !p.queue_rows || !p.route_bytes || !p.index_entry_bytes || !c.index_entries ||
        !c.checkpoint_bytes || !c.records || p.segments>UINT64_MAX/p.segment_bytes ||
        p.index_entry_bytes>UINT64_MAX/c.index_entries) return {};
    const auto owner=p.segments*p.segment_bytes;
    constexpr auto stride=runtime::owner_frame_header_and_trailer_v1+8*CounterCodecV1::width;
    const __uint128_t bytes=__uint128_t(owner)+p.route_bytes+p.index_entry_bytes*c.index_entries+
        __uint128_t(2)*c.checkpoint_bytes+
        __uint128_t(p.queue_rows)*sizeof(runtime::OwnerRecordV1<CounterEventV1,CounterViewV1>);
    const __uint128_t source=__uint128_t(stride)*c.records;
    const __uint128_t space=2*source+__uint128_t(3)*c.checkpoint_bytes;
    if (bytes>memory_.available() || space>storage_left()) return {};
    auto ram=memory_.reserve(U(bytes));
    if (!ram) return {};
    std::lock_guard guard(disk_->mutex);
    const U left=storage_left();
    if (space>left) return {};
    // Retained files already consume disk blocks. Conservatively include
    // all active scratch commitments, including other cold workers.
    const U active=disk_->capacity-left-disk_->retained;
    // Check resident growth and the process-wide logical live set separately.
    // Existing resident pages may already belong to other leases or readers.
    if (sample && (bytes+sample->rss_bytes>limits.rss_ceiling ||
        memory_capacity_-memory_.available()>limits.rss_ceiling ||
        space+active+limits.disk_floor>sample->disk_available)) return {};
    disk_->left.fetch_sub(U(space));
    std::shared_ptr<const void> disk(disk_.get(),Reservation{disk_,U(space),U(source)});
    return {std::move(ram),std::move(disk),owner,U(bytes),U(space)};
  }
  Custody keep(Reservation* charge,const Path& path,const File& file) const {
    if (runtime::HotPathIoScopeV1::active() || path.empty() ||
        path.native().find('\0')!=std::string::npos || !file.length ||
        file.length!=file.file_size || file.file_size>disk_->capacity) return {};
    struct stat st{};
    if (::lstat(path.c_str(),&st)!=0 || !S_ISREG(st.st_mode)) return {};
    auto source=std::make_shared<Source>();
    source->fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOCTTY);
    if (source->fd<0 || ::fstat(source->fd,&st) || !S_ISREG(st.st_mode) ||
        U(st.st_dev)!=file.device || U(st.st_ino)!=file.inode ||
        st.st_size<0 || U(st.st_size)!=file.file_size ||
        runtime::verified_file_cut_v1(path)!=file) return {};
    source->file=file;
    std::lock_guard guard(disk_->mutex);
    const auto bytes=file.file_size;
    if (bytes>(charge ? charge->source_limit : storage_left()) ||
        !disk_->files.emplace(Key{file.device,file.inode},source).second) return {};
    if (charge) {
      charge->remaining-=bytes;
      charge->source_limit=0;
    } else disk_->left.fetch_sub(bytes);
    disk_->retained+=bytes;
    Custody result;
    result.source_=source;
    return result;
  }
};
}

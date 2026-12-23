#include <gtrader/ems/gro2_wal_v1.hpp>
#include "gro2_packed_history_v1.hpp"
#include "gro2_history_verifier_v1.hpp"
#include "gro2_history_reader_v1.hpp"
#include "gro2_quorum_head_v1.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/journal_commit_v1.hpp>
#include <gtrader/runtime/journal_file_io_v1.hpp>
#include <gtrader/runtime/journal_read_team_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace gtrader::ems {
namespace {
// A read consumes its bytes before entering another verifier or callback.
thread_local std::span<std::uint8_t> worker_block{};
thread_local detail::Gro2HistoryReaderV1* history_reader{};
}

Gro2VerificationWorkspaceV1::Gro2VerificationWorkspaceV1(bool parallel_history)
    :Gro2VerificationWorkspaceV1(parallel_history,ActiveReads::Serial) {}

Gro2VerificationWorkspaceV1::Gro2VerificationWorkspaceV1(bool parallel_history,ActiveReads active)
    :bytes_(capacity*(parallel_history && active==ActiveReads::Parallel ?
                     runtime::JournalReadTeamV1::lanes : 1)),previous_(worker_block),
     reader_(parallel_history ? std::make_unique<detail::Gro2HistoryReaderV1>() : nullptr),
     previous_reader_(history_reader) {
  worker_block=bytes_;
  history_reader=reader_.get();
}

Gro2VerificationWorkspaceV1::~Gro2VerificationWorkspaceV1() {
  worker_block=previous_;
  history_reader=previous_reader_;
}

std::filesystem::path gro2_continuation_path_v1(
    std::filesystem::path source,std::size_t generation) {
  source+=".g2s";
  if (generation) {
    source+=".";
    source+=std::to_string(generation);
  }
  return source;
}

namespace {
constexpr std::size_t kFrameBytes=Gro2FrameV1{}.size();
constexpr std::size_t kVerificationBlockBytes=64*kFrameBytes;
std::span<std::uint8_t> verification_block(
    std::array<std::uint8_t,kVerificationBlockBytes>& local) noexcept {
  return worker_block.empty() ? std::span<std::uint8_t>{local} :
      worker_block.first(Gro2VerificationWorkspaceV1::capacity);
}
constexpr std::size_t kReadyRiskTokenField=10;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
std::atomic<bool> gro2_read_metrics_enabled{};
std::atomic<std::uint64_t> gro2_pread_calls{};
std::atomic<std::uint64_t> gro2_bytes_returned{};
std::atomic<std::uint64_t> gro2_archive_bytes_returned{};
std::atomic<std::uint64_t> gro2_cut_store_bytes_returned{};
std::atomic<std::uint64_t> gro2_archive_validation_ns{};
std::atomic<std::uint64_t> gro2_archive_hash_ns{};
std::atomic<std::uint64_t> gro2_cut_store_verify_ns{};
std::atomic<std::uint64_t> gro2_archive_compare_bytes{};
std::atomic<std::uint64_t> gro2_archive_compare_ns{};
std::atomic<std::uint64_t> gro2_witness_checks{},gro2_witness_bytes{},gro2_witness_syncs{};
std::atomic<std::uint64_t> gro2_manifest_commits{};
std::atomic<std::uint64_t> gro2_manifest_precheck_ns{};
std::atomic<std::uint64_t> gro2_manifest_encode_write_ns{};
std::atomic<std::uint64_t> gro2_manifest_fsync_ns{};
std::atomic<std::uint64_t> gro2_manifest_postcheck_ns{};
std::atomic<bool> gro2_write_metrics_enabled{};
std::atomic<std::uint64_t> gro2_write_calls{};
std::atomic<std::uint64_t> gro2_bytes_written{};
std::atomic<std::uint64_t> gro2_durable_syncs{};
std::atomic<std::uint64_t> gro2_file_growth_bytes{};
std::atomic<std::uint64_t> gro2_write_measurement_errors{};
std::array<std::atomic<std::uint64_t>,static_cast<std::size_t>(
    Gro2RotationPhaseV1::Count)> gro2_rotation_ns{};
thread_local std::optional<std::chrono::steady_clock::time_point> rotation_start;
std::atomic<std::uint64_t> gro2_process_roundtrip_ns{};
std::atomic<std::uint64_t> gro2_process_service_ns{};
std::atomic<std::uint64_t> gro2_quorum_ns{};
struct QuorumTiming {
  std::atomic<std::uint64_t> calls{},ns{};
};
std::array<QuorumTiming,static_cast<std::size_t>(
    detail::Gro2QuorumPhaseV1::Count)> gro2_quorum_phases{};
std::atomic<std::uint64_t> gro2_plan_misses{},gro2_token_misses{};
std::atomic<std::uint64_t> gro2_active_ready_reads{},gro2_historical_ready_reads{};
std::atomic<std::uint64_t> gro2_tiered_checks{},gro2_audit_runs{},gro2_audit_payload_bytes{};
void count_lookup(std::atomic<std::uint64_t>& counter) noexcept {
  if (gro2_read_metrics_enabled.load(std::memory_order_relaxed))
    counter.fetch_add(1,std::memory_order_relaxed);
}
std::atomic<std::uint64_t> gro2_process_requests{};
std::atomic<std::uint64_t> gro2_process_ipc_bytes{};
std::atomic<std::uint64_t> gro2_process_read_bytes{};
std::atomic<std::uint64_t> gro2_process_cpu_ns{},gro2_quorum_transactions{};
std::atomic<std::uint64_t> gro2_ready_sync_ns{};
std::atomic<std::uint64_t> gro2_unknown_sync_ns{};
#endif

bool same_file(int fd,const std::filesystem::path& path) noexcept {
  struct stat opened{},named{};
  return fd>=0 && ::fstat(fd,&opened)==0 &&
         ::lstat(path.c_str(),&named)==0 &&
         S_ISREG(opened.st_mode) && S_ISREG(named.st_mode) &&
         opened.st_dev==named.st_dev && opened.st_ino==named.st_ino;
}
using detail::same_times;
bool sync_parent(const std::filesystem::path& path) {
  const auto parent=path.has_parent_path() ? path.parent_path()
                                            : std::filesystem::path(".");
  const int fd=::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
std::size_t read_prefix_at(int fd,std::uint64_t offset,
                           std::span<std::uint8_t> bytes,
                           Gro2ReadStatsV1* stats=nullptr) noexcept {
  std::size_t at{};
  while (at<bytes.size()) {
    if (stats) ++stats->pread_calls;
    const auto n=::pread(fd,bytes.data()+at,bytes.size()-at,
                         static_cast<off_t>(offset+at));
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    if (gro2_read_metrics_enabled.load(std::memory_order_relaxed)) {
      gro2_pread_calls.fetch_add(1,std::memory_order_relaxed);
      if (n>0)
        gro2_bytes_returned.fetch_add(static_cast<std::uint64_t>(n),
                                      std::memory_order_relaxed);
    }
#endif
    if (n<0 && errno==EINTR) continue;
    if (n<=0) break;
    at+=static_cast<std::size_t>(n);
    if (stats) stats->bytes_read+=static_cast<std::uint64_t>(n);
  }
  if (stats) stats->complete_frames_read+=at/kFrameBytes;
  return at;
}
bool read_at(int fd,std::uint64_t offset,std::span<std::uint8_t> bytes,
             Gro2ReadStatsV1* stats=nullptr) noexcept {
  return read_prefix_at(fd,offset,bytes,stats)==bytes.size();
}
// Share only the bounded byte comparison. Each caller still owns its file
// identity, custody and before/after checks. Never reuse a prior observation.
bool matches_range(int fd,std::uint64_t offset,std::span<const std::uint8_t> expected,
                   Gro2ReadStatsV1* stats=nullptr,
                   std::span<const std::uint8_t> pending={},
                   std::span<std::uint8_t> scratch={}) noexcept {
  std::array<std::uint8_t,kVerificationBlockBytes> local;
  const auto block=scratch.empty() ? verification_block(local) : scratch;
  // Compare the suffix independently, including when it crosses a block.
  while (!expected.empty() || !pending.empty()) {
    const auto old=std::min(block.size(),expected.size());
    const auto extra=std::min(block.size()-old,pending.size());
    const auto bytes=block.first(old+extra);
    if (!read_at(fd,offset,bytes,stats) ||
        !std::equal(bytes.begin(),bytes.begin()+old,expected.begin()) ||
        (extra && !std::equal(bytes.begin()+old,bytes.end(),pending.begin()))) return false;
    offset+=bytes.size();
    expected=expected.subspan(old);
    pending=pending.subspan(extra);
  }
  return true;
}

// A single complete active image, including the frame awaiting retention.
// The caller holds the descriptor and performs all before/after checks.
// Each lane sees only its read buffer and this immutable comparison input.
bool active_matches(int fd,std::span<const std::uint8_t> image,
                    std::span<const std::uint8_t> pending,Gro2ReadStatsV1& stats) noexcept {
  static constexpr auto width=Gro2VerificationWorkspaceV1::capacity;
  constexpr auto lanes=runtime::JournalReadTeamV1::lanes;
  const auto length=image.size()+pending.size();
  if (!history_reader || worker_block.size()==width || length<lanes*width)
    return matches_range(fd,0,image,&stats,pending);
  if (worker_block.size()!=lanes*width || pending.size()>kFrameBytes ||
      image.size()%kFrameBytes || runtime::HotPathIoScopeV1::active()) return false;
  struct Batch {
    int fd;
    std::span<const std::uint8_t> image,pending;
    std::span<std::uint8_t> buffers;
    std::size_t count;
    std::atomic<std::size_t> next{};
    std::array<Gro2ReadStatsV1,lanes> stats{};
    std::array<bool,lanes> matched{};
  } batch{fd,image,pending,worker_block,1+(length-1)/width};
  if (!history_reader->read_team().run(&batch,[](void* context,std::size_t lane) noexcept {
        auto& b=*static_cast<Batch*>(context);
        const auto buffer=b.buffers.subspan(lane*width,width);
        for (;;) {
          const auto ticket=b.next.fetch_add(1,std::memory_order_relaxed);
          if (ticket>=b.count) break;
          const auto offset=ticket*width;
          const auto part=b.image.subspan(offset,std::min(width,b.image.size()-offset));
          const auto tail=ticket+1==b.count ? b.pending : b.pending.first(0);
          if (!matches_range(b.fd,offset,part,&b.stats[lane],tail,buffer)) return;
        }
        b.matched[lane]=true;
      })) return false;
  // Account for all completed and partial reads even if one lane failed.
  for (const auto& lane:batch.stats) {
    stats.pread_calls+=lane.pread_calls;
    stats.bytes_read+=lane.bytes_read;
    stats.complete_frames_read+=lane.complete_frames_read;
  }
  return std::all_of(batch.matched.begin(),batch.matched.end(),[](bool ok){ return ok; });
}

struct Gro2CommitContextV1 {
  const std::function<ssize_t(int,const void*,std::size_t)>* write{};
  const std::function<int(int)>* sync{};
};

ssize_t gro2_commit_write_v1(void* opaque,int descriptor,
    const std::uint8_t* bytes,std::size_t size) noexcept {
  const auto& context=*static_cast<Gro2CommitContextV1*>(opaque);
  ssize_t result=-1;
  try {
    result=(*context.write)(descriptor,bytes,size);
  } catch (...) {
    errno=EIO;
  }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (gro2_write_metrics_enabled.load(std::memory_order_relaxed)) {
    gro2_write_calls.fetch_add(1,std::memory_order_relaxed);
    if (result>0)
      gro2_bytes_written.fetch_add(static_cast<std::uint64_t>(result),
                                   std::memory_order_relaxed);
  }
#endif
  return result;
}

int gro2_commit_sync_v1(void* opaque,int descriptor) noexcept {
  const auto& context=*static_cast<Gro2CommitContextV1*>(opaque);
  try {
    return (*context.sync)(descriptor);
  } catch (...) {
    errno=EIO;
    return -1;
  }
}

class ScopedDescriptor {
  int fd_;
public:
  explicit ScopedDescriptor(int fd) noexcept :fd_(fd) {}
  ScopedDescriptor(const ScopedDescriptor&)=delete;
  ScopedDescriptor& operator=(const ScopedDescriptor&)=delete;
  ~ScopedDescriptor() { if (fd_>=0) ::close(fd_); }
  [[nodiscard]] int get() const noexcept { return fd_; }
  [[nodiscard]] int release() noexcept { return std::exchange(fd_,-1); }
};

bool same_identity(const struct stat& a,const struct stat& b) noexcept {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino;
}

bool same_snapshot(const struct stat& a,const struct stat& b) noexcept {
  return same_identity(a,b) && a.st_size==b.st_size && same_times(a,b);
}

using detail::HistoryCustody;
using detail::Gro2HistoryVerifierV1;

using CheckpointImage=std::array<std::uint8_t,64>;

CheckpointImage checkpoint_image(const Gro2PrefixCutV1& cut) noexcept {
  CheckpointImage image{'G','2','P','1'};
  std::size_t offset=8;
  for (const auto value:{cut.device,cut.inode,cut.byte_cut}) {
    for (int shift=56;shift>=0;shift-=8)
      image[offset++]=static_cast<std::uint8_t>(value>>shift);
  }
  std::copy(cut.sha256.begin(),cut.sha256.end(),image.begin()+offset);
  return image;
}

bool valid_checkpoint_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.has_filename() &&
         path.native().find('\0')==std::filesystem::path::string_type::npos &&
         path==path.lexically_normal();
}

bool checkpoint_matches(int descriptor,int directory,
    const std::filesystem::path& filename,const std::filesystem::path& path,
    const struct stat& expected,const CheckpointImage& image) {
  struct stat before{},after{},entry{};
  CheckpointImage observed;
  return S_ISREG(expected.st_mode) &&
         expected.st_size==static_cast<off_t>(image.size()) &&
         ::fstat(descriptor,&before)==0 && same_snapshot(expected,before) &&
         runtime::journal_read_exact_v1(descriptor,0,observed.data(),observed.size()) &&
         observed==image &&
         ::fstat(descriptor,&after)==0 && same_snapshot(before,after) &&
         ::fstatat(directory,filename.c_str(),&entry,AT_SYMLINK_NOFOLLOW)==0 &&
         S_ISREG(entry.st_mode) && same_snapshot(after,entry) &&
         same_file(descriptor,path);
}

constexpr std::size_t kMaxSegmentFrames=16384;
constexpr std::size_t kArchiveHeaderBytes=80;
constexpr std::size_t kArchiveEntryBytes=48;
constexpr char kArchiveCatalogName[]="catalog.g2a";

std::string segment_name(std::size_t index) {
  return std::to_string(index)+".gro2";
}

Gro2ArchiveFileIdV1 archive_file_id(const struct stat& info) noexcept {
  return {static_cast<std::uint64_t>(info.st_dev),
          static_cast<std::uint64_t>(info.st_ino)};
}

bool archive_file_id_matches(const struct stat& info,
    const Gro2ArchiveFileIdV1& expected) noexcept {
  const auto actual=archive_file_id(info);
  return actual.device==expected.device && actual.inode==expected.inode;
}

bool archive_shape_valid(std::size_t segment_frames,std::uint64_t byte_cut) noexcept {
  return segment_frames>0 && segment_frames<=kMaxSegmentFrames &&
         byte_cut>0 && byte_cut%kFrameBytes==0;
}

constexpr std::size_t kMaxPackedBytes=32U*1024U*1024U;

bool archive_layout_valid(const Gro2SegmentArchiveV1& archive) noexcept {
  const auto size=archive.source.byte_cut;
  if (!archive.packed_bytes) return archive_shape_valid(archive.segment_frames,size);
  return size && size<=kMaxPackedBytes && size%kFrameBytes==0 &&
         archive.segment_frames==size/kFrameBytes && archive.segments.size()==1 &&
         archive.packed_bytes<=kMaxPackedBytes;
}

bool split_layout_valid(const Gro2SplitSnapshotV1& snapshot) noexcept {
  return archive_layout_valid(snapshot.archive) &&
      (!snapshot.archive.packed_bytes ||
       (snapshot.continuation_bytes==0 && snapshot.active_segment_frames &&
        snapshot.active_segment_frames<=kMaxSegmentFrames));
}

std::uint64_t physical_prefix_size(const Gro2SegmentArchiveV1& archive) noexcept {
  return archive.packed_bytes ? archive.packed_bytes : archive.source.byte_cut;
}

std::uint64_t segment_count(std::uint64_t byte_cut,std::size_t segment_bytes) noexcept {
  return (byte_cut-1)/segment_bytes+1;
}

void append_archive_integer(std::vector<std::uint8_t>& image,std::uint64_t value) {
  for (int shift=56;shift>=0;shift-=8)
    image.push_back(static_cast<std::uint8_t>(value>>shift));
}

std::vector<std::uint8_t> archive_catalog(const Gro2SegmentArchiveV1& archive) {
  // G2A2 has one extra word immediately after the magic. Reserve the
  // complete encoding before writing its first byte, including that word.
  std::vector<std::uint8_t> image;
  image.reserve(kArchiveHeaderBytes+(archive.packed_bytes ? 8 : 0)+
                archive.segments.size()*kArchiveEntryBytes);
  const std::array<std::uint8_t,8> header{'G','2','A','1',0,0,0,0};
  for (const auto byte:header) image.push_back(byte);
  if (archive.packed_bytes) {
    image[3]='2';
    append_archive_integer(image,archive.packed_bytes);
  }
  append_archive_integer(image,archive.segment_frames);
  append_archive_integer(image,archive.source.device);
  append_archive_integer(image,archive.source.inode);
  append_archive_integer(image,archive.source.byte_cut);
  append_archive_integer(image,archive.segments.size());
  const auto& source_sha=archive.source.sha256;
  image.insert(image.end(),source_sha.begin(),source_sha.end());
  for (const auto& segment:archive.segments) {
    append_archive_integer(image,segment.file.device);
    append_archive_integer(image,segment.file.inode);
    image.insert(image.end(),segment.sha256.begin(),segment.sha256.end());
  }
  return image;
}

std::optional<Gro2ArchiveFileIdV1> write_archive_file(int directory,
    const char* name,std::span<const std::uint8_t> bytes) {
  const ScopedDescriptor file(::openat(directory,name,
      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
  const auto fd=file.get();
  struct stat info{};
  if (fd<0 || ::flock(fd,LOCK_EX|LOCK_NB)!=0 ||
      !runtime::journal_write_exact_v1(fd,bytes.data(),bytes.size()) ||
      ::fchmod(fd,0400)!=0 || ::fsync(fd)!=0 || ::fstat(fd,&info)!=0)
    return std::nullopt;
  return archive_file_id(info);
}

bool archive_entry_matches(int directory,const char* name,
    const struct stat& expected) noexcept {
  struct stat named{};
  return ::fstatat(directory,name,&named,AT_SYMLINK_NOFOLLOW)==0 &&
         S_ISREG(named.st_mode) && same_snapshot(expected,named);
}

template<class ReadContent>
bool check_archive_file(int directory,const char* name,
    const Gro2ArchiveFileIdV1& expected,std::size_t length,
    struct stat& snapshot,ReadContent read_content,HistoryCustody* custody) {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const bool measure=gro2_read_metrics_enabled.load(std::memory_order_relaxed);
  const auto validation_start=measure ? std::chrono::steady_clock::now() :
                                        std::chrono::steady_clock::time_point{};
#endif
  const ScopedDescriptor file(::openat(directory,name,
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  const auto fd=file.get();
  struct stat before{};
  const bool valid=fd>=0 && ::fstat(fd,&before)==0 && S_ISREG(before.st_mode) &&
         archive_file_id_matches(before,expected) &&
         before.st_size==static_cast<off_t>(length) &&
         ::flock(fd,LOCK_SH|LOCK_NB)==0 &&
         (!custody || custody->watch(fd)) &&
         read_content(fd) &&
         ::fstat(fd,&snapshot)==0 && same_snapshot(before,snapshot) &&
         archive_entry_matches(directory,name,snapshot);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (measure) {
    const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-validation_start).count();
    if (elapsed>0) gro2_archive_validation_ns.fetch_add(
        static_cast<std::uint64_t>(elapsed),std::memory_order_relaxed);
  }
  // Count only complete, validated archive reads. Failed/partial reads are
  // deliberately excluded from this diagnostic counter.
  if (valid && gro2_read_metrics_enabled.load(std::memory_order_relaxed))
    gro2_archive_bytes_returned.fetch_add(length,std::memory_order_relaxed);
#endif
  return valid;
}

template<class CheckBytes>
bool read_archive_file(int directory,const char* name,
    const Gro2ArchiveFileIdV1& expected,std::span<std::uint8_t> buffer,
    struct stat& snapshot,CheckBytes check_bytes,HistoryCustody* custody=nullptr) {
  return check_archive_file(directory,name,expected,buffer.size(),snapshot,[&](int fd) {
    return runtime::journal_read_exact_v1(fd,0,buffer.data(),buffer.size()) &&
           check_bytes(buffer);
  },custody);
}

// Use only a verified recovery image or the independently encoded catalog. Finish
// comparing the entire open file before the visitor sees any bytes. A
// nested source check may reuse the block, never the reference itself.
bool archive_matches(int fd,std::span<const std::uint8_t> reference,
                     [[maybe_unused]] bool prefix) noexcept {
  if (reference.empty()) return false;
  std::array<std::uint8_t,kVerificationBlockBytes> local;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const bool timing=prefix && gro2_read_metrics_enabled.load(std::memory_order_relaxed);
#else
  constexpr bool timing=false;
#endif
  const auto compared=runtime::journal_compare_range_v1(
      fd,0,reference,verification_block(local),timing);
  if (compared.status!=runtime::JournalCompareStatusV1::Equal) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (timing) {
    gro2_archive_compare_bytes.fetch_add(compared.matched_bytes,std::memory_order_relaxed);
    gro2_archive_compare_ns.fetch_add(compared.comparison_time.count(),std::memory_order_relaxed);
  }
#endif
  return true;
}

// Both physical files are compared against the same recovered image.
// The caller retains the original lease and replica lock through the join.
bool history_pair_matches(int source,int replica,std::span<const std::uint8_t> expected) {
  if (!history_reader) return false;
  const auto compare=[](int fd,std::size_t offset,std::span<const std::uint8_t> part,
                        std::span<std::uint8_t> scratch) noexcept {
    return matches_range(fd,offset,part,nullptr,{},scratch);
  };
  std::chrono::nanoseconds* measure=nullptr;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  std::chrono::nanoseconds elapsed{};
  if (gro2_read_metrics_enabled.load(std::memory_order_relaxed)) measure=&elapsed;
#endif
  if (!history_reader->pair(source,replica,expected,compare,measure)) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (measure) {
    gro2_archive_compare_bytes.fetch_add(expected.size(),std::memory_order_relaxed);
    gro2_archive_compare_ns.fetch_add(elapsed.count(),std::memory_order_relaxed);
  }
#endif
  return true;
}

bool unique_recovered_tokens(std::vector<std::uint64_t>& tokens) {
  std::sort(tokens.begin(),tokens.end());
  return std::adjacent_find(tokens.begin(),tokens.end())==tokens.end();
}

std::filesystem::path retirement_marker(std::filesystem::path path) {
  path+=".g2w";
  return path;
}

int open_admission_directory(const std::filesystem::path& path) {
#ifdef __APPLE__
  constexpr int flags=O_SEARCH|O_CLOEXEC;
#elif defined(O_PATH)
  constexpr int flags=O_PATH|O_DIRECTORY|O_CLOEXEC;
#else
  constexpr int flags=O_RDONLY|O_DIRECTORY|O_CLOEXEC;
#endif
  return ::open(path.c_str(),flags);
}

bool legacy_admission_open(int directory,const std::filesystem::path& marker,
    Gro2WalStatusV1& status) noexcept {
  struct stat info{};
  if (::fstatat(directory,marker.c_str(),&info,AT_SYMLINK_NOFOLLOW)==0) {
    status=Gro2WalStatusV1::Retired;
    return false;
  }
  // This lookup names a single entry. An overlong basename cannot be
  // created by the retirement publisher on this filesystem either.
  return errno==ENOENT || errno==ENAMETOOLONG;
}

int open_locked_retirement_source(const std::filesystem::path& path) {
  ScopedDescriptor source(::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  if (source.get()<0 || !same_file(source.get(),path) ||
      ::flock(source.get(),LOCK_EX|LOCK_NB)!=0) return -1;
  return source.release();
}

using WriterRetirementImage=std::array<std::uint8_t,40>;

std::size_t active_frame_limit(const Gro2SplitSnapshotV1& snapshot) noexcept {
  return snapshot.active_segment_frames ? snapshot.active_segment_frames :
                                         snapshot.archive.segment_frames;
}

std::optional<WriterRetirementImage> writer_retirement_image(
    const Gro2SplitSnapshotV1& snapshot) {
  if (!split_layout_valid(snapshot) || snapshot.active_segment_frames>kMaxSegmentFrames)
    return std::nullopt;
  auto binding=archive_catalog(snapshot.archive);
  for (const auto* path:{&snapshot.source_path,&snapshot.archive.path,
                         &snapshot.continuation_path}) {
    const auto& bytes=path->native();
    append_archive_integer(binding,bytes.size());
    binding.insert(binding.end(),bytes.begin(),bytes.end());
  }
  for (const auto& file:{snapshot.archive.directory,snapshot.archive.catalog,
                         snapshot.continuation.file}) {
    append_archive_integer(binding,file.device);
    append_archive_integer(binding,file.inode);
  }
  append_archive_integer(binding,snapshot.continuation_bytes);
  const auto& digest=snapshot.continuation.sha256;
  binding.insert(binding.end(),digest.begin(),digest.end());
  const bool explicit_limit=snapshot.active_segment_frames!=0;
  if (explicit_limit) append_archive_integer(binding,snapshot.active_segment_frames);
  if (!snapshot.witness_path.empty()) {
    if (!snapshot.archive.packed_bytes || !valid_checkpoint_path(snapshot.witness_path))
      return std::nullopt;
    const auto& path=snapshot.witness_path.native();
    append_archive_integer(binding,path.size());
    binding.insert(binding.end(),path.begin(),path.end());
  }
  const auto& quorum=snapshot.quorum;
  if (quorum!=Gro2QuorumConfigV1{}) {
    if (snapshot.witness_path.empty() || !detail::Gro2QuorumHeadV1::valid(quorum))
      return std::nullopt;
    binding.insert(binding.end(),{'G','2','Q','1'});
    append_archive_integer(binding,quorum.cluster_id);
    append_archive_integer(binding,quorum.port);
    binding.insert(binding.end(),quorum.nonce.begin(),quorum.nonce.end());
    if (quorum.reserved_append) binding.insert(binding.end(),{'G','2','W','6'});
    if (quorum.archive_window_ms) {
      binding.insert(binding.end(),{'G','2','W','5'});
      append_archive_integer(binding,quorum.archive_window_ms);
    }
  }
  std::array<std::uint8_t,32> hash;
  if (!runtime::plugin_sha256_bytes_v1(binding,hash)) return std::nullopt;
  const auto version=quorum.reserved_append ? '6' : quorum.archive_window_ms ? '5' : quorum.cluster_id ? '4' :
      !snapshot.witness_path.empty() ? '3' : (explicit_limit ? '2' : '1');
  WriterRetirementImage image{'G','2','W',static_cast<std::uint8_t>(version)};
  std::copy(hash.begin(),hash.end(),image.begin()+8);
  return image;
}

using ContinuationActivationImage=std::array<std::uint8_t,96>;

ContinuationActivationImage continuation_activation_image(
    const WriterRetirementImage& binding,const Gro2ArchiveFileIdV1& retirement_marker,
    const Gro2ArchiveFileIdV1& activation_marker,
    const Gro2ArchiveFileIdV1& active,std::uint64_t frames,bool rotated=false) noexcept {
  ContinuationActivationImage image{'G','2','N',
      static_cast<std::uint8_t>(rotated ? '2' : '1')};
  std::copy(binding.begin()+8,binding.end(),image.begin()+8);
  std::size_t offset=binding.size();
  for (const auto value:{retirement_marker.device,retirement_marker.inode,
                        activation_marker.device,activation_marker.inode,
                        active.device,active.inode,frames}) {
    for (int shift=56;shift>=0;shift-=8)
      image[offset++]=static_cast<std::uint8_t>(value>>shift);
  }
  return image;
}

template<std::size_t Size>
bool retirement_marker_matches(int directory,const std::filesystem::path& name,
    const std::filesystem::path& parent,const Gro2ArchiveFileIdV1& id,
    const std::array<std::uint8_t,Size>& expected,HistoryCustody* custody=nullptr) {
  std::array<std::uint8_t,Size> bytes{};
  struct stat marker{},opened_parent{},named_parent{};
  if (!(read_archive_file(directory,name.c_str(),id,bytes,marker,
      [&](std::span<const std::uint8_t>) { return bytes==expected; },custody) &&
      ::fstat(directory,&opened_parent)==0 && ::stat(parent.c_str(),&named_parent)==0 &&
      same_identity(opened_parent,named_parent) &&
      archive_entry_matches(directory,name.c_str(),marker))) return false;
  if (custody) custody->record(parent/name,marker);
  return true;
}
} // namespace

#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
void begin_gro2_rotation_timing_v1() noexcept {
  rotation_start=std::chrono::steady_clock::now();
}

void finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1 phase) noexcept {
  if (!rotation_start) return; // Standalone recovery has no Rotate RPC.
  const auto now=std::chrono::steady_clock::now();
  const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(now-*rotation_start);
  gro2_rotation_ns[static_cast<std::size_t>(phase)].fetch_add(ns.count(),std::memory_order_relaxed);
  if (phase==Gro2RotationPhaseV1::Confirm) rotation_start.reset();
  else rotation_start=now;
}

void account_gro2_quorum_transport_v1(detail::Gro2QuorumPhaseV1 phase,
                                       std::uint64_t elapsed) noexcept {
  if (gro2_read_metrics_enabled.load(std::memory_order_relaxed)) {
    gro2_quorum_transactions.fetch_add(1,std::memory_order_relaxed);
    gro2_quorum_ns.fetch_add(elapsed,std::memory_order_relaxed);
    if (const auto i=static_cast<std::size_t>(phase);i<gro2_quorum_phases.size()) {
      gro2_quorum_phases[i].calls.fetch_add(1,std::memory_order_relaxed);
      gro2_quorum_phases[i].ns.fetch_add(elapsed,std::memory_order_relaxed);
    }
  }
}

Gro2ArchiveProgressV1 gro2_archive_progress_v1() noexcept {
  constexpr auto order=std::memory_order_relaxed;
  using Phase=detail::Gro2QuorumPhaseV1;
  const auto phase=[](Phase value) -> const QuorumTiming& {
    return gro2_quorum_phases[static_cast<std::size_t>(value)];
  };
  return {gro2_archive_bytes_returned.load(order),gro2_archive_validation_ns.load(order),
          gro2_process_requests.load(order),gro2_process_service_ns.load(order),
          phase(Phase::Observe).ns.load(order),phase(Phase::Prepare).ns.load(order),
          phase(Phase::Commit).ns.load(order),phase(Phase::Observe).calls.load(order)};
}

void reset_gro2_read_metrics_v1() noexcept {
  gro2_read_metrics_enabled.store(false,std::memory_order_relaxed);
  gro2_pread_calls.store(0,std::memory_order_relaxed);
  gro2_bytes_returned.store(0,std::memory_order_relaxed);
  gro2_archive_bytes_returned.store(0,std::memory_order_relaxed);
  gro2_cut_store_bytes_returned.store(0,std::memory_order_relaxed);
  gro2_archive_validation_ns.store(0,std::memory_order_relaxed);
  gro2_archive_hash_ns.store(0,std::memory_order_relaxed);
  gro2_cut_store_verify_ns.store(0,std::memory_order_relaxed);
  gro2_archive_compare_bytes.store(0,std::memory_order_relaxed);
  gro2_archive_compare_ns.store(0,std::memory_order_relaxed);
  gro2_witness_checks.store(0,std::memory_order_relaxed);
  gro2_witness_bytes.store(0,std::memory_order_relaxed);
  gro2_witness_syncs.store(0,std::memory_order_relaxed);
  rotation_start.reset();
  for (auto& ns:gro2_rotation_ns) ns.store(0,std::memory_order_relaxed);
  gro2_manifest_commits.store(0,std::memory_order_relaxed);
  gro2_manifest_precheck_ns.store(0,std::memory_order_relaxed);
  gro2_manifest_encode_write_ns.store(0,std::memory_order_relaxed);
  gro2_manifest_fsync_ns.store(0,std::memory_order_relaxed);
  gro2_manifest_postcheck_ns.store(0,std::memory_order_relaxed);
  gro2_process_roundtrip_ns.store(0,std::memory_order_relaxed);
  gro2_process_service_ns.store(0,std::memory_order_relaxed);
  gro2_quorum_ns.store(0,std::memory_order_relaxed);
  for (auto& phase:gro2_quorum_phases) {
    phase.calls.store(0,std::memory_order_relaxed);
    phase.ns.store(0,std::memory_order_relaxed);
  }
  gro2_plan_misses.store(0,std::memory_order_relaxed);
  gro2_token_misses.store(0,std::memory_order_relaxed);
  gro2_active_ready_reads.store(0,std::memory_order_relaxed);
  gro2_historical_ready_reads.store(0,std::memory_order_relaxed);
  gro2_process_requests.store(0,std::memory_order_relaxed);
  gro2_process_ipc_bytes.store(0,std::memory_order_relaxed);
  gro2_process_read_bytes.store(0,std::memory_order_relaxed);
  gro2_process_cpu_ns.store(0,std::memory_order_relaxed);
  gro2_quorum_transactions.store(0,std::memory_order_relaxed);
  gro2_tiered_checks.store(0,std::memory_order_relaxed);
  gro2_audit_runs.store(0,std::memory_order_relaxed);
  gro2_audit_payload_bytes.store(0,std::memory_order_relaxed);
  gro2_read_metrics_enabled.store(true,std::memory_order_relaxed);
}

Gro2ReadMetricsV1 gro2_read_metrics_v1() noexcept {
  gro2_read_metrics_enabled.store(false,std::memory_order_relaxed);
  Gro2ReadMetricsV1 result{gro2_pread_calls.load(std::memory_order_relaxed),
          gro2_bytes_returned.load(std::memory_order_relaxed),
          gro2_archive_bytes_returned.load(std::memory_order_relaxed),
          gro2_cut_store_bytes_returned.load(std::memory_order_relaxed),
          gro2_archive_validation_ns.load(std::memory_order_relaxed),
          gro2_archive_hash_ns.load(std::memory_order_relaxed),
          gro2_cut_store_verify_ns.load(std::memory_order_relaxed),
          gro2_archive_compare_bytes.load(std::memory_order_relaxed),
          gro2_archive_compare_ns.load(std::memory_order_relaxed),
          gro2_manifest_commits.load(std::memory_order_relaxed),
          gro2_manifest_precheck_ns.load(std::memory_order_relaxed),
          gro2_manifest_encode_write_ns.load(std::memory_order_relaxed),
          gro2_manifest_fsync_ns.load(std::memory_order_relaxed),
          gro2_manifest_postcheck_ns.load(std::memory_order_relaxed),
          gro2_witness_checks.load(std::memory_order_relaxed),
          gro2_witness_bytes.load(std::memory_order_relaxed),
          gro2_witness_syncs.load(std::memory_order_relaxed),
          gro2_process_requests.load(std::memory_order_relaxed),
          gro2_process_ipc_bytes.load(std::memory_order_relaxed),
          gro2_process_read_bytes.load(std::memory_order_relaxed),
          gro2_process_cpu_ns.load(std::memory_order_relaxed),
          gro2_quorum_transactions.load(std::memory_order_relaxed),
          gro2_process_roundtrip_ns.load(std::memory_order_relaxed),
          gro2_process_service_ns.load(std::memory_order_relaxed),
          gro2_quorum_ns.load(std::memory_order_relaxed),
          gro2_plan_misses.load(std::memory_order_relaxed),
          gro2_token_misses.load(std::memory_order_relaxed),
          gro2_active_ready_reads.load(std::memory_order_relaxed),
          gro2_historical_ready_reads.load(std::memory_order_relaxed),
          gro2_tiered_checks.load(std::memory_order_relaxed),
          gro2_audit_runs.load(std::memory_order_relaxed),
          gro2_audit_payload_bytes.load(std::memory_order_relaxed)};
  for (std::size_t i=0;i<gro2_rotation_ns.size();++i)
    result.rotation_ns[i]=gro2_rotation_ns[i].load(std::memory_order_relaxed);
  for (std::size_t i=0;i<gro2_quorum_phases.size();++i)
    result.quorum_phases[i]={gro2_quorum_phases[i].calls.load(std::memory_order_relaxed),
                            gro2_quorum_phases[i].ns.load(std::memory_order_relaxed)};
  return result;
}

void reset_gro2_write_metrics_v1() noexcept {
  gro2_write_metrics_enabled.store(false,std::memory_order_relaxed);
  gro2_write_calls.store(0,std::memory_order_relaxed);
  gro2_bytes_written.store(0,std::memory_order_relaxed);
  gro2_durable_syncs.store(0,std::memory_order_relaxed);
  gro2_file_growth_bytes.store(0,std::memory_order_relaxed);
  gro2_write_measurement_errors.store(0,std::memory_order_relaxed);
  gro2_ready_sync_ns.store(0,std::memory_order_relaxed);
  gro2_unknown_sync_ns.store(0,std::memory_order_relaxed);
  gro2_write_metrics_enabled.store(true,std::memory_order_relaxed);
}

Gro2WriteMetricsV1 gro2_write_metrics_v1() noexcept {
  gro2_write_metrics_enabled.store(false,std::memory_order_relaxed);
  return {gro2_write_calls.load(std::memory_order_relaxed),
          gro2_bytes_written.load(std::memory_order_relaxed),
          gro2_durable_syncs.load(std::memory_order_relaxed),
          gro2_file_growth_bytes.load(std::memory_order_relaxed),
          gro2_write_measurement_errors.load(std::memory_order_relaxed),
          gro2_ready_sync_ns.load(std::memory_order_relaxed),
          gro2_unknown_sync_ns.load(std::memory_order_relaxed)};
}

// The parent samples the process-backed writer on the same offer boundary
// as the local writer. Count physical reads once, including repeated scans.
void account_gro2_process_io_v1(const Gro2ReadMetricsV1& reads,
                                const Gro2WriteMetricsV1& writes) noexcept {
  constexpr auto order=std::memory_order_relaxed;
  if (gro2_read_metrics_enabled.load(order)) {
    gro2_pread_calls.fetch_add(reads.pread_calls,order);
    gro2_bytes_returned.fetch_add(reads.bytes_returned,order);
    gro2_archive_bytes_returned.fetch_add(reads.archive_bytes_returned,order);
    gro2_cut_store_bytes_returned.fetch_add(reads.cut_store_bytes_returned,order);
    gro2_archive_validation_ns.fetch_add(reads.archive_validation_ns,order);
    gro2_archive_hash_ns.fetch_add(reads.archive_hash_ns,order);
    gro2_cut_store_verify_ns.fetch_add(reads.cut_store_verify_ns,order);
    gro2_archive_compare_bytes.fetch_add(reads.archive_compare_bytes,order);
    gro2_archive_compare_ns.fetch_add(reads.archive_compare_ns,order);
    for (std::size_t i=0;i<gro2_rotation_ns.size();++i)
      gro2_rotation_ns[i].fetch_add(reads.rotation_ns[i],order);
    gro2_manifest_commits.fetch_add(reads.manifest_commits,order);
    gro2_manifest_precheck_ns.fetch_add(reads.manifest_precheck_ns,order);
    gro2_manifest_encode_write_ns.fetch_add(reads.manifest_encode_write_ns,order);
    gro2_manifest_fsync_ns.fetch_add(reads.manifest_fsync_ns,order);
    gro2_manifest_postcheck_ns.fetch_add(reads.manifest_postcheck_ns,order);
    gro2_witness_checks.fetch_add(reads.witness_checks,order);
    gro2_witness_bytes.fetch_add(reads.witness_bytes_returned,order);
    gro2_witness_syncs.fetch_add(reads.witness_syncs,order);
    gro2_process_roundtrip_ns.fetch_add(reads.process_roundtrip_ns,order);
    gro2_process_service_ns.fetch_add(reads.process_service_ns,order);
    gro2_quorum_ns.fetch_add(reads.quorum_ns,order);
    for (std::size_t i=0;i<gro2_quorum_phases.size();++i) {
      gro2_quorum_phases[i].calls.fetch_add(reads.quorum_phases[i].calls,order);
      gro2_quorum_phases[i].ns.fetch_add(reads.quorum_phases[i].ns,order);
    }
    gro2_plan_misses.fetch_add(reads.plan_misses,order);
    gro2_token_misses.fetch_add(reads.token_misses,order);
    gro2_active_ready_reads.fetch_add(reads.active_ready_reads,order);
    gro2_historical_ready_reads.fetch_add(reads.historical_ready_reads,order);
    gro2_tiered_checks.fetch_add(reads.tiered_checks,order);
    gro2_audit_runs.fetch_add(reads.audit_runs,order);
    gro2_audit_payload_bytes.fetch_add(reads.audit_payload_bytes,order);
    gro2_process_requests.fetch_add(reads.process_requests,order);
    gro2_process_ipc_bytes.fetch_add(reads.process_ipc_bytes,order);
    gro2_process_read_bytes.fetch_add(reads.process_read_bytes,order);
    gro2_process_cpu_ns.fetch_add(reads.process_cpu_ns,order);
    gro2_quorum_transactions.fetch_add(reads.quorum_transactions,order);
  }
  if (gro2_write_metrics_enabled.load(order)) {
    gro2_write_calls.fetch_add(writes.write_calls,order);
    gro2_bytes_written.fetch_add(writes.bytes_written,order);
    gro2_durable_syncs.fetch_add(writes.durable_syncs,order);
    gro2_file_growth_bytes.fetch_add(writes.file_growth_bytes,order);
    gro2_write_measurement_errors.fetch_add(writes.measurement_errors,order);
    gro2_ready_sync_ns.fetch_add(writes.ready_sync_ns,order);
    gro2_unknown_sync_ns.fetch_add(writes.unknown_sync_ns,order);
  }
}
#endif

namespace {
constexpr std::size_t kCutBodyBytes=88;
using ContinuationCutRecord=std::array<std::uint8_t,kCutBodyBytes+32>;
using ContinuationSealImage=std::array<std::uint8_t,8+ContinuationCutRecord{}.size()+16>;

struct SealedGeneration {
  Gro2SealedContinuationV1 receipt;
  std::filesystem::path name,activation_name,seal_name;
  ContinuationActivationImage activation;
  ContinuationSealImage seal;
};

bool cut_shape_valid(const Gro2ContinuationCutV1& cut) noexcept {
  const auto size=cut.active.byte_cut;
  return cut.logical_base>0 && cut.logical_base%kFrameBytes==0 &&
         size%kFrameBytes==0 && size<=kMaxSegmentFrames*kFrameBytes &&
         cut.logical_base<=std::numeric_limits<std::uint64_t>::max()-size &&
         (size>0 || cut.active.sha256==std::array<std::uint8_t,32>{});
}

bool same_cut_segment(const Gro2ContinuationCutV1& a,
                      const Gro2ContinuationCutV1& b) noexcept {
  return a.activation_marker.device==b.activation_marker.device &&
         a.activation_marker.inode==b.activation_marker.inode &&
         a.logical_base==b.logical_base && a.active.device==b.active.device &&
         a.active.inode==b.active.inode;
}

// Bind both live and recovered successors to their absolute record position.
// The first retained cut may already contain frames. Only a verified append
// advances latest_, and no position check substitutes for reading old bytes.
bool next_cut_at(const Gro2ContinuationCutV1& initial,
                 const Gro2ContinuationCutV1& previous,
                 const Gro2ContinuationCutV1& next,std::size_t offset) noexcept {
  constexpr auto width=ContinuationCutRecord{}.size();
  return offset && offset%width==0 && offset/width<=kMaxSegmentFrames &&
         same_cut_segment(initial,next) && same_cut_segment(previous,next) &&
         next.active.byte_cut==initial.active.byte_cut+(offset/width)*kFrameBytes &&
         next.active.byte_cut==previous.active.byte_cut+kFrameBytes;
}

bool same_cut(const Gro2ContinuationCutV1& current,
              const Gro2ContinuationCutV1& expected) noexcept {
  return same_cut_segment(current,expected) &&
         current.active.byte_cut==expected.active.byte_cut &&
         current.active.sha256==expected.active.sha256;
}

std::optional<ContinuationCutRecord> encode_cut_record(
    const Gro2ContinuationCutV1& cut,bool tip=false) noexcept {
  if (!cut_shape_valid(cut)) return std::nullopt;
  ContinuationCutRecord record{'G','2','C','1'};
  if (tip) record[3]='2';
  std::size_t offset=8;
  for (const auto value:{cut.activation_marker.device,cut.activation_marker.inode,
                        cut.logical_base,cut.active.device,cut.active.inode,
                        cut.active.byte_cut})
    for (int shift=56;shift>=0;shift-=8)
      record[offset++]=static_cast<std::uint8_t>(value>>shift);
  std::copy(cut.active.sha256.begin(),cut.active.sha256.end(),record.begin()+offset);
  std::array<std::uint8_t,32> digest;
  if (!runtime::plugin_sha256_bytes_v1(std::span(record).first(kCutBodyBytes),digest))
    return std::nullopt;
  std::copy(digest.begin(),digest.end(),record.begin()+kCutBodyBytes);
  return record;
}

std::optional<Gro2ContinuationCutV1> decode_cut_record(
    std::span<const std::uint8_t,ContinuationCutRecord{}.size()> record,bool tip=false) noexcept {
  Gro2ContinuationCutV1 cut;
  std::size_t offset=8;
  for (auto* value:{&cut.activation_marker.device,&cut.activation_marker.inode,
                   &cut.logical_base,&cut.active.device,&cut.active.inode,
                   &cut.active.byte_cut}) {
    for (std::size_t n=0;n<8;++n) *value=(*value<<8)|record[offset++];
  }
  std::copy_n(record.begin()+offset,cut.active.sha256.size(),cut.active.sha256.begin());
  const auto canonical=encode_cut_record(cut,tip);
  if (!canonical || !std::equal(record.begin(),record.end(),canonical->begin()))
    return std::nullopt;
  return cut;
}

// Take one descriptor snapshot and compare the name against that same
// snapshot. A second fstat inside same_file() would check a different instant.
bool capture_custody(int fd,const std::filesystem::path& path,
    const Gro2ArchiveFileIdV1& id,std::size_t size,struct stat& out) noexcept {
  struct stat named{};
  return fd>=0 && ::fstat(fd,&out)==0 && S_ISREG(out.st_mode) && out.st_nlink==1 &&
         archive_file_id_matches(out,id) && out.st_size==static_cast<off_t>(size) &&
         ::lstat(path.c_str(),&named)==0 && S_ISREG(named.st_mode) &&
         named.st_nlink==1 && same_snapshot(out,named);
}

bool custodied_file_matches(int fd,const std::filesystem::path& path,
    const Gro2ArchiveFileIdV1& id,std::span<const std::uint8_t> expected,
    [[maybe_unused]] bool cut_store=false,
    std::span<const std::uint8_t> pending={}) noexcept {
  struct stat before{},after{};
  if (!capture_custody(fd,path,id,expected.size()+pending.size(),before)) return false;
  if (!matches_range(fd,0,expected,nullptr,pending)) return false;
  const bool valid=capture_custody(fd,path,id,expected.size()+pending.size(),after) &&
                   same_snapshot(before,after);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (valid && cut_store && gro2_read_metrics_enabled.load(std::memory_order_relaxed))
    gro2_cut_store_bytes_returned.fetch_add(expected.size()+pending.size(),std::memory_order_relaxed);
#endif
  return valid;
}
// The serialized writer has captured this exact cut on a synced descriptor.
std::optional<Gro2ContinuationCutStoreReceiptV1> publish_verified_continuation_cut_store(
    const std::filesystem::path& path,const Gro2WalV1& wal,
    const Gro2ContinuationCutV1& cut,bool tip=false) {
  if (!valid_checkpoint_path(path) || (tip && cut.active.byte_cut)) return std::nullopt;
  const auto encoded=encode_cut_record(cut,tip);
  if (!encoded) return std::nullopt;
  const ScopedDescriptor fd(::open(path.c_str(),
      O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
  struct stat info{};
  if (fd.get()<0 || ::flock(fd.get(),LOCK_EX|LOCK_NB)!=0 ||
      ::fstat(fd.get(),&info)!=0) return std::nullopt;
  const Gro2ContinuationCutStoreReceiptV1 receipt{path,archive_file_id(info),cut,tip};
  if (!runtime::journal_write_exact_v1(fd.get(),encoded->data(),encoded->size()) ||
      ::fsync(fd.get())!=0 || !sync_parent(path) || !wal.healthy() ||
      !custodied_file_matches(fd.get(),receipt.path,receipt.file,*encoded,true)) return std::nullopt;
  return receipt;
}
} // namespace

std::optional<Gro2ContinuationCutStoreReceiptV1> publish_gro2_continuation_cut_store_v1(
    const std::filesystem::path& path,const Gro2WalV1& wal) {
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path))
    return std::nullopt;
  const auto cut=wal.capture_continuation_cut();
  return cut ? publish_verified_continuation_cut_store(path,wal,*cut) : std::nullopt;
}

std::optional<Gro2ContinuationCutStoreReceiptV1> publish_gro2_witnessed_tip_v1(
    const std::filesystem::path& path,const Gro2WalV1& wal) {
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path)) return std::nullopt;
  const auto cut=wal.capture_continuation_cut();
  return cut ? publish_verified_continuation_cut_store(path,wal,*cut,true) : std::nullopt;
}

Gro2ContinuationCutStoreV1::Gro2ContinuationCutStoreV1(
    Gro2ContinuationCutStoreReceiptV1 receipt)
    :receipt_(std::move(receipt)),latest_(receipt_.initial),owner_pid_(::getpid()) {
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(receipt_.path))
    return;
  ScopedDescriptor fd(::open(receipt_.path.c_str(),
      O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  constexpr auto record_size=ContinuationCutRecord{}.size();
  struct stat info{};
  if (!same_file(fd.get(),receipt_.path) || ::flock(fd.get(),LOCK_EX|LOCK_NB)!=0 ||
      ::fstat(fd.get(),&info)!=0 || info.st_nlink!=1 ||
      !archive_file_id_matches(info,receipt_.file) || info.st_size<=0) return;
  const auto size=static_cast<std::uint64_t>(info.st_size);
  if (size%record_size || size>(kMaxSegmentFrames+1)*record_size) return;
  const auto initial=encode_cut_record(receipt_.initial);
  if (!initial) return;
  bytes_.resize(static_cast<std::size_t>(size));
  if (!read_at(fd.get(),0,bytes_)) return;
  if (receipt_.witnessed_tip) {
    if (size!=record_size || receipt_.initial.active.byte_cut) return;
    const auto head=decode_cut_record(std::span<const std::uint8_t,record_size>(
        bytes_.data(),record_size),true);
    if (!head || !same_cut_segment(*head,receipt_.initial)) return;
    // A decoded head is only a recovery candidate. The witness and the
    // independently hashed WAL must agree before a writer can use it.
    latest_=*head;
  } else if (!std::equal(initial->begin(),initial->end(),bytes_.begin())) return;
  for (std::size_t offset=record_size;offset<bytes_.size();offset+=record_size) {
    const auto cut=decode_cut_record(
        std::span<const std::uint8_t,record_size>(bytes_.data()+offset,record_size));
    if (!cut || !next_cut_at(receipt_.initial,latest_,*cut,offset)) return;
    latest_=*cut;
  }
  if (::fsync(fd.get())==0 &&
      custodied_file_matches(fd.get(),receipt_.path,receipt_.file,bytes_,true)) {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    // The initial read_at above is also a complete verified cut-store read.
    if (gro2_read_metrics_enabled.load(std::memory_order_relaxed))
      gro2_cut_store_bytes_returned.fetch_add(bytes_.size(),std::memory_order_relaxed);
#endif
    descriptor_=fd.release();
  }
}

Gro2ContinuationCutStoreV1::~Gro2ContinuationCutStoreV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

namespace {
bool verify_cut_bytes(int fd,const Gro2ContinuationCutStoreReceiptV1& receipt,
    std::span<const std::uint8_t> expected,std::span<const std::uint8_t> pending={}) noexcept {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const bool measure=gro2_read_metrics_enabled.load(std::memory_order_relaxed);
  const auto started=measure ? std::chrono::steady_clock::now() :
                               std::chrono::steady_clock::time_point{};
#endif
  const bool matches=custodied_file_matches(
      fd,receipt.path,receipt.file,expected,true,pending);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (measure) {
    const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-started).count();
    if (elapsed>0) gro2_cut_store_verify_ns.fetch_add(
        static_cast<std::uint64_t>(elapsed),std::memory_order_relaxed);
  }
#endif
  return matches;
}

} // namespace

bool Gro2ContinuationCutStoreV1::bytes_match(
    std::span<const std::uint8_t> pending) const noexcept {
  if (owner_pid_!=::getpid() || runtime::HotPathIoScopeV1::active() || failed_)
    return false;
  return verify_cut_bytes(descriptor_,receipt_,bytes_,pending);
}

std::optional<Gro2ContinuationCutV1> Gro2ContinuationCutStoreV1::latest() const noexcept {
  return bytes_match() ? std::optional(latest_) : std::nullopt;
}

bool Gro2ContinuationCutStoreV1::retain(const Gro2ContinuationCutV1& cut) {
  if (receipt_.witnessed_tip) return retain_tip(cut);
  return retain_checked(cut,[] { return true; });
}

template<class Check>
bool Gro2ContinuationCutStoreV1::retain_checked(const Gro2ContinuationCutV1& cut,Check check) {
  if (receipt_.witnessed_tip || !bytes_match() || !same_cut_segment(latest_,cut)) return false;
  if (cut.active.byte_cut==latest_.active.byte_cut)
    return cut.active.sha256==latest_.active.sha256;
  if (!next_cut_at(receipt_.initial,latest_,cut,bytes_.size())) return false;
  const auto encoded=encode_cut_record(cut);
  if (!encoded) return false;
  const auto offset=static_cast<off_t>(bytes_.size());
  // Allocate before I/O. Do not grow the trusted image until the exact
  // 120-byte record and all prior bytes have independently matched.
  if (bytes_.capacity()-bytes_.size()<encoded->size())
    bytes_.reserve(std::min(2*bytes_.size(),(kMaxSegmentFrames+1)*encoded->size()));
  if (::lseek(descriptor_,0,SEEK_END)!=offset ||
      !runtime::journal_write_exact_v1(descriptor_,encoded->data(),encoded->size()) ||
      ::fsync(descriptor_)!=0 || !check() || !bytes_match(*encoded)) {
    failed_=true;
    return false;
  }
  bytes_.insert(bytes_.end(),encoded->begin(),encoded->end());
  latest_=cut;
  return true;
}

// G2H1 is a fixed high-water record outside the route directory. Its
// canonical image commits to the independently pinned manifest and witness
// identities, last chained manifest digest, generation and exact active cut.
// Any torn write or disagreement requires recovery under independent custody.
// This is an additional veto. Both copies and every seal remain mandatory.
class Gro2StorageWitnessV1 {
  using Head=detail::Gro2QuorumHeadV1;
  std::unique_ptr<Head> quorum_{};
  using Digest=std::array<std::uint8_t,32>;
  using Image=std::array<std::uint8_t,232>;
  Gro2StorageWitnessReceiptV1 receipt_;
  using Reserved=detail::Gro2ReservedAppendV1;
  std::unique_ptr<Reserved> reservation_;
  const bool reserved_;
  Digest proof_{};
  std::optional<Image> predecessor_;
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
  std::optional<runtime::Sha256PrefixV1> projected_;
#endif
  Digest root_{},tip_{};
  Gro2ContinuationCutV1 cut_;
  std::uint64_t generation_{};
  Image bytes_{};
  const pid_t owner_{::getpid()};
  ScopedDescriptor file_;
  using Selection=std::function<const Gro2ContinuationCutStoreV1*()>;
  Selection selected_;
  bool verify_selected(const Gro2ContinuationCutV1& expected) const noexcept {
    const auto* store=selected_ ? selected_() : nullptr;
    if (!store) return false;
    const auto cut=store->latest();
    return cut && same_cut(*cut,expected);
  }
  std::chrono::steady_clock::time_point archive_deadline_{};
  bool can_advance() noexcept {
    if (archive_deadline_==std::chrono::steady_clock::time_point{} ||
        std::chrono::steady_clock::now()<archive_deadline_) return true;
    quarantine();
    return false;
  }
  bool failed_{true};

  std::optional<Image> image(const Digest& tip,std::uint64_t generation,
                             const Gro2ContinuationCutV1& cut) const noexcept {
    const auto encoded=encode_cut_record(cut);
    if (!encoded) return std::nullopt;
    Image result{'G','2','H','1'};
    std::copy(root_.begin(),root_.end(),result.begin()+8);
    for (std::size_t i=0;i<8;++i)
      result[40+i]=static_cast<std::uint8_t>(generation>>(56-8*i));
    std::copy(tip.begin(),tip.end(),result.begin()+48);
    std::copy(encoded->begin(),encoded->end(),result.begin()+80);
    static_assert(80+ContinuationCutRecord{}.size()+Digest{}.size()==Image{}.size());
    Digest digest;
    if (!runtime::plugin_sha256_bytes_v1(std::span(result).first<200>(),digest))
      return std::nullopt;
    std::copy(digest.begin(),digest.end(),result.begin()+200);
    return result;
  }

  bool verify(const Image& expected) const noexcept {
    const auto suffix=reserved_ ? std::span<const std::uint8_t>(proof_) :
                                  std::span<const std::uint8_t>{};
    const bool match=custodied_file_matches(file_.get(),receipt_.path,receipt_.file,expected,
                                            false,suffix);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    if (match && gro2_read_metrics_enabled.load(std::memory_order_relaxed)) {
      gro2_witness_checks.fetch_add(1,std::memory_order_relaxed);
      gro2_witness_bytes.fetch_add(expected.size()+suffix.size(),std::memory_order_relaxed);
    }
#endif
    return match;
  }

  // This accumulator predicts a candidate only. The WAL maintains its own
  // digest after syncing and comparing the frame. A mismatch poisons both.
  bool reserve_frame(std::span<const std::uint8_t> prefix,
                     std::span<const std::uint8_t> frame) noexcept try {
    if (!reservation_ || predecessor_ || prefix.size()!=cut_.active.byte_cut ||
        frame.size()!=kFrameBytes || prefix.size()>=kMaxSegmentFrames*kFrameBytes) return false;
    auto next=cut_;
    next.active.byte_cut+=frame.size();
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
    if (!projected_) {
      projected_.emplace();
      if (!prefix.empty() && !projected_->append(prefix)) return false;
    }
    Digest prior{};
    if (projected_->size()!=prefix.size() ||
        (!prefix.empty() && !projected_->snapshot(prefix.size(),prior)) ||
        prior!=cut_.active.sha256 || !projected_->append(frame) ||
        !projected_->snapshot(next.active.byte_cut,next.active.sha256)) return false;
    const auto expected=image(tip_,generation_,next);
    if (!expected || !reservation_->reserve_bound(bytes_,frame,*expected)) return false;
#else
    std::vector<std::uint8_t> proposed(prefix.begin(),prefix.end());
    proposed.insert(proposed.end(),frame.begin(),frame.end());
    if (!runtime::plugin_sha256_bytes_v1(proposed,next.active.sha256)) return false;
    const auto expected=image(tip_,generation_,next);
    if (!expected || !reservation_->reserve(bytes_,proposed,*expected)) return false;
#endif
    predecessor_=bytes_;
    return true;
  } catch (...) { return false; }

  bool replace(const Digest& tip,std::uint64_t generation,
               const Gro2ContinuationCutV1& cut) noexcept {
    const auto next=image(tip,generation,cut);
    if (!next || !current()) return false;
    const bool rotating=generation!=generation_;
    if (reserved_ && (!reservation_ || (rotating ? predecessor_.has_value() :
        (!predecessor_ || *predecessor_!=bytes_)))) return false;
    // Latch uncertainty before the first byte can reach the witness.
    failed_=true;
    if (reserved_ && rotating) proof_={};
    if (::lseek(file_.get(),0,SEEK_SET)!=0 ||
        !runtime::journal_write_exact_v1(file_.get(),next->data(),next->size()) ||
        (reserved_ && rotating && !runtime::journal_write_exact_v1(
             file_.get(),proof_.data(),proof_.size())) ||
        ::fsync(file_.get())!=0 || !verify(*next)) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    if (gro2_read_metrics_enabled.load(std::memory_order_relaxed))
      gro2_witness_syncs.fetch_add(1,std::memory_order_relaxed);
#endif
    if (reserved_) {
      if (rotating) {
        if (!reservation_->commit_rotation(bytes_,*next)) return false;
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
        projected_.reset();
#endif
      } else {
        // Release only after WAL, selected cut and witness are durable.
        // A prior receipt left on disk cannot satisfy the new reservation.
        const auto ticket=reservation_->release(*next);
        if (!ticket || !verify(*next)) return false;
        proof_=*ticket;
        Digest observed{};
        if (::lseek(file_.get(),next->size(),SEEK_SET)!=static_cast<off_t>(next->size()) ||
            !runtime::journal_write_exact_v1(file_.get(),proof_.data(),proof_.size()) ||
            ::fsync(file_.get())!=0 || !read_at(file_.get(),next->size(),observed) ||
            observed!=proof_ || !verify(*next)) {
          // Even a reported sync failure may have written the complete
          // receipt. Veto a subsequent clean-looking reopen at the authority.
          quarantine();
          return false;
        }
        if (!reservation_->confirm(observed)) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
        if (gro2_read_metrics_enabled.load(std::memory_order_relaxed))
          gro2_witness_syncs.fetch_add(1,std::memory_order_relaxed);
#endif
        predecessor_.reset();
      }
    } else if (quorum_) {
      const auto change=generation==generation_ ? Head::Change::Append : Head::Change::Rotate;
      if (!can_advance() || !quorum_->commit(change,bytes_,*next)) return false;
      // Read back an append before retain_current_cut's final full scan.
      // Rotation checks the new head after installing its successor.
      if (change==Head::Change::Append && !quorum_->current()) return false;
    }
    tip_=tip;
    generation_=generation;
    cut_=cut;
    bytes_=*next;
    failed_=false;
    return true;
  }
public:
  // The manifest authenticates the expected record independently. Never
  // reconstruct an expected head from a witness read or repair it on open.
  Gro2StorageWitnessV1(const Gro2StorageWitnessReceiptV1& receipt,
      const Digest& root,const Digest& tip,std::uint64_t generation,
      const Gro2ContinuationCutV1& cut,ScopedDescriptor& file,bool create,bool reserved)
      :receipt_(receipt),reserved_(reserved),root_(root),tip_(tip),cut_(cut),generation_(generation),
       file_(file.release()) {
    const auto initial=image(tip,generation,cut);
    if (!initial || file_.get()<0) return;
    // The suffix is an untrusted candidate until open checks its commitment.
    if (reserved_ && !create && !read_at(file_.get(),initial->size(),proof_)) return;
    if (create && (!runtime::journal_write_exact_v1(
           file_.get(),initial->data(),initial->size()) ||
         (reserved_ && !runtime::journal_write_exact_v1(file_.get(),proof_.data(),proof_.size())) ||
         ::fsync(file_.get())!=0 || !sync_parent(receipt_.path))) return;
    if (!verify(*initial) || (!create && (::fsync(file_.get())!=0 || !verify(*initial))))
      return;
    bytes_=*initial;
    failed_=false;
  }

  std::uint64_t provision(const Gro2QuorumConfigV1& config) {
    if (reserved_) {
      auto head=Reserved::loopback(config,root_);
      return head && current() ? head->create(bytes_) : 0;
    }
    auto head=Head::loopback(config,root_);
    return head && current() ? head->create(bytes_) : 0;
  }
  bool attach(const Gro2QuorumConfigV1& config,std::uint64_t creation,bool writer) {
    if (reserved_) {
      reservation_=Reserved::loopback(config,root_);
      return reservation_ && current() && reservation_->open(creation,bytes_,proof_,writer) && current();
    }
    quorum_=Head::loopback(config,root_);
    return quorum_ && current() && quorum_->open(creation,bytes_,writer) && current();
  }
  bool quorum_current() const noexcept {
    return reserved_ ? reservation_ && reservation_->current() : quorum_ && quorum_->current();
  }
  std::uint64_t transactions() const noexcept {
    if (reservation_) return reservation_->transactions();
    return quorum_ ? quorum_->transactions() : 0;
  }
  void audit_until(std::chrono::steady_clock::time_point deadline) noexcept {
    archive_deadline_=deadline;
  }
  bool prepare(Head::Change action,std::span<const std::uint8_t> frame,
               std::span<const std::uint8_t> prefix={}) noexcept {
    if (reserved_) {
      if (reservation_ && current() && (action==Head::Change::Append ?
          reserve_frame(prefix,frame) : frame.empty() && reservation_->prepare_rotation(bytes_)))
        return true;
      failed_=true;
      return false;
    }
    if (!quorum_) return true;
    if (current() && can_advance() && quorum_->prepare(action,frame) && can_advance()) return true;
    failed_=true;
    return false;
  }
  void block_reopen() noexcept {
    if (reservation_) reservation_->block_reopen();
    if (quorum_) quorum_->block_reopen();
  }
  void quarantine() noexcept {
    if (reservation_) {
      failed_=true;
      reservation_->quarantine();
    }
    if (quorum_) {
      failed_=true;
      quorum_->quarantine();
    }
  }
  void revoke() noexcept { failed_=true; }
  void bind(Selection select) { selected_=std::move(select); }
  bool retained() const noexcept {
    // The bound manifest's healthy() starts with current() on this exact
    // witness. In an audited worker there is no intervening I/O to bracket.
    // Revocation must still stop us before following the manifest pointer.
    if (archive_deadline_!=std::chrono::steady_clock::time_point{})
      return !failed_ && verify_selected(cut_);
    return current() && verify_selected(cut_);
  }
  bool selects_tip(const Gro2ContinuationCutStoreV1* store,
                     const Gro2ContinuationCutV1& expected,bool advancing) const noexcept {
    // The serialized writer must hold the acknowledged intent for this
    // predecessor. Commit still compares the remote revision after readback.
    if (advancing && reserved_ && (!reservation_ || !predecessor_ || *predecessor_!=bytes_ ||
        !reservation_->pending_append())) return false;
    return (!advancing || !quorum_ || quorum_->prepared_append(bytes_)) &&
           selected_ && matches(expected) && selected_()==store;
  }
  bool append_entry(bool active) const noexcept {
    if (!active) return retained();
    // Only the audited G2W5 worker selects an active append. Keep the
    // binding and live witness check. Before prepare, every hit or miss
    // in read_plan_status brackets the full WAL read with retained(),
    // including the selected store's lifetime, manifest and exact cut.
    return quorum_ && selected_ && current();
  }
  bool current() const noexcept {
    return !failed_ && owner_==::getpid() && !runtime::HotPathIoScopeV1::active() &&
           verify(bytes_);
  }
  bool matches(const Gro2ContinuationCutV1& cut) const noexcept {
    return same_cut_segment(cut_,cut) && cut_.active.byte_cut==cut.active.byte_cut &&
           cut_.active.sha256==cut.active.sha256 && current();
  }
  bool retain(const Gro2ContinuationCutV1& cut) noexcept {
    if (!same_cut_segment(cut_,cut) || !current() || !verify_selected(cut)) return false;
    if (cut.active.byte_cut==cut_.active.byte_cut) return matches(cut);
    return cut.active.byte_cut==cut_.active.byte_cut+kFrameBytes &&
           replace(tip_,generation_,cut);
  }
  // Only the built-in G2W5 writer reaches this path. The old selected cut
  // must match the witness exactly, then retain_checked reads every old byte.
  // After sync, check the witness and binding before the one full read-back.
  // latest_ cannot advance until all three checks have succeeded.
  bool retain_active(Gro2ContinuationCutStoreV1& store,std::uint64_t generation,
                     const Gro2ContinuationCutV1& cut) {
    if (failed_ || !quorum_ || generation!=generation_ || !selected_ ||
        selected_()!=&store || !same_cut(cut_,store.latest_) ||
        cut.active.byte_cut!=cut_.active.byte_cut+kFrameBytes) return false;
    return store.retain_checked(cut,[&] { return current() && selected_()==&store; }) &&
           replace(tip_,generation_,cut);
  }
  bool rotate(const Digest& tip,std::uint64_t generation,
              const Gro2ContinuationCutV1& previous,const Gro2ContinuationCutV1& next) noexcept {
    return generation==generation_+1 && !next.active.byte_cut &&
           previous.logical_base+previous.active.byte_cut==next.logical_base &&
           matches(previous) && replace(tip,generation,next);
  }
};

// The WAL already contains all frames. The bounded file names its exact
// durable frontier. Do not publish a new frontier or try an older record
// after a torn write. The independent witness advances only after readback.
bool Gro2ContinuationCutStoreV1::retain_tip(const Gro2ContinuationCutV1& cut) {
  const auto guard=tip_guard_.lock();
  const bool advancing=!same_cut(latest_,cut);
  if (!guard || !guard->selects_tip(this,latest_,advancing) || !bytes_match() ||
      !same_cut_segment(latest_,cut)) return false;
  if (same_cut(latest_,cut)) return true;
  if (cut.active.byte_cut!=latest_.active.byte_cut+kFrameBytes) return false;
  const auto encoded=encode_cut_record(cut,true);
  if (!encoded || encoded->size()!=bytes_.size()) return false;
  failed_=true;
  if (::lseek(descriptor_,0,SEEK_SET)!=0 ||
      !runtime::journal_write_exact_v1(descriptor_,encoded->data(),encoded->size()) ||
      ::fsync(descriptor_)!=0 || !guard->selects_tip(this,latest_,true) ||
      !verify_cut_bytes(descriptor_,receipt_,*encoded))
    return false;
  std::copy(encoded->begin(),encoded->end(),bytes_.begin());
  latest_=cut;
  failed_=false;
  return true;
}

namespace {
// Only expected bytes move between generations. No descriptor, verified
// observation, audit deadline or business index can be carried here.
struct HistoryImages {
  std::vector<std::uint8_t> prefix,seals;
};
}

struct Gro2WalV1::ActiveContinuation {
  // Read-only physical history. It has neither the WAL descriptor, the
  // cut writer nor any publication or witness advancement capability.
  struct LocalHistory {
    Gro2WriterRetirementV1 retirement;
    std::vector<SealedGeneration> sealed;
    WriterRetirementImage retirement_image;
    Gro2HistoryVerifierV1 verifier;
    // Expected bytes from verified recovery, never proof of continued custody.
    HistoryImages images{};
    std::vector<std::uint8_t> scratch{};
    template<class Replay>
    [[nodiscard]] bool restore(int source,std::uint64_t base,std::size_t generation,
                               HistoryImages* prior,const Replay& replay);
    [[nodiscard]] bool verify(int source,const std::filesystem::path& path,
        Gro2ArchiveFileIdV1 marker,const ContinuationActivationImage& activation,
        bool witnessed,bool sealing,HistoricalFrameCapture* historical);
  } history;
  Gro2SplitWriterLeaseV1 lease;
  Gro2ArchiveFileIdV1 marker;
  Gro2ArchiveFileIdV1 active;
  ContinuationActivationImage activation_image;
  std::uint64_t base;
  std::size_t capacity_bytes;
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
  // Expected active bytes only. The next generation starts with a new
  // accumulator even if it acquires the previous writer's business indexes.
  runtime::Sha256PrefixV1 active_sha{};
#endif
};

#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
std::array<std::size_t,3> gro2_image_capacities_for_test(const Gro2WalV1& wal) noexcept {
  if (!wal.continuation_) return {};
  const auto& active=*wal.continuation_;
  return {active.history.images.prefix.capacity(),active.history.images.seals.capacity(),
          active.history.scratch.capacity()};
}
#endif

// No persistent or caller-supplied index can enter this path. The manifest
// moves all indexes out of a sealed writer before releasing its locks.
struct Gro2WalV1::RotationIndex {
  Gro2SealedContinuationV1 seal;
  decltype(entries_) entries;
  decltype(ready_versions_) versions;
  decltype(ready_risk_tokens_) frozen;
  decltype(appended_risk_tokens_) appended;
  // Private one-use checkpoint. These are expected bytes only. No file
  // observation, lease or authority to publish crosses the handoff.
  std::vector<SealedGeneration> history;
  HistoryImages images;
  std::array<std::uint8_t,32> manifest_tip;
  // The retired queue can only veto this particular live transfer.
  std::optional<detail::HistoryVeto> veto;
};

struct Gro2WalV1::HistoricalFrameCapture {
  const std::uint64_t offset{UINT64_MAX}; // No logical frame requested for a full scan.
  Gro2FrameV1 frame{};
  bool found{};
  HistoryCustody custody{};
  HistoryCustody* continuous{};
  HistoryCustody& observation() noexcept { return continuous ? *continuous : custody; }
};

Gro2WalV1::Gro2WalV1(std::filesystem::path path,Gro2WalOpenModeV1 mode,
                     std::function<int(int)> sync,
                     std::function<ssize_t(int,const void*,std::size_t)> write)
    :path_(std::move(path)),owner_pid_(::getpid()),
     sync_(sync ? std::move(sync) : std::function<int(int)>(::fsync)),
     write_(write ? std::move(write) :
            std::function<ssize_t(int,const void*,std::size_t)>(::write)) {
  try {
    if (path_.native().find('\0')!=std::filesystem::path::string_type::npos) return;
    const auto name=path_.filename();
    // An empty basename does not name a WAL file.
    if (name.empty()) return;
    const auto parent=path_.has_parent_path() ? path_.parent_path() : std::filesystem::path(".");
    const ScopedDescriptor directory(open_admission_directory(parent));
    if (directory.get()<0) {
      if (errno==ENOENT && mode==Gro2WalOpenModeV1::RecoverExisting)
        status_=Gro2WalStatusV1::Missing;
      return;
    }
    const auto marker=retirement_marker(name);
    if (!legacy_admission_open(directory.get(),marker,status_)) return;
    bool created=false;
    if (mode==Gro2WalOpenModeV1::CreateIfMissing ||
        mode==Gro2WalOpenModeV1::CreateNew) {
      descriptor_=::openat(directory.get(),name.c_str(),
                           O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
      if (descriptor_>=0) created=true;
      else if (errno!=EEXIST || mode==Gro2WalOpenModeV1::CreateNew) return;
    }
    if (descriptor_<0)
      descriptor_=::openat(directory.get(),name.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC);
    if (descriptor_<0) {
      if (errno==ENOENT) status_=Gro2WalStatusV1::Missing;
      return;
    }
    if (::flock(descriptor_,LOCK_EX|LOCK_NB)!=0) {
      status_=errno==EWOULDBLOCK ? Gro2WalStatusV1::WriterBusy :
                                  Gro2WalStatusV1::IoError;
      return;
    }
    if (!same_file(descriptor_,path_)) return;
    if (!legacy_admission_open(directory.get(),marker,status_)) {
      ::close(descriptor_);
      descriptor_=-1;
      return;
    }
    if (created && !sync_parent(path_)) return;
    recover();
  } catch (...) {
    if (descriptor_>=0) ::close(descriptor_);
    descriptor_=-1;
    status_=Gro2WalStatusV1::IoError;
  }
}

Gro2WalV1::Gro2WalV1(const Gro2WriterRetirementV1& retirement,
                     Gro2WalOpenModeV1 mode,std::function<int(int)> sync,
                     std::function<ssize_t(int,const void*,std::size_t)> write)
    :Gro2WalV1(retirement,{},mode,nullptr,std::move(sync),std::move(write)) {}

Gro2WalV1::Gro2WalV1(const Gro2WriterRetirementV1& retirement,
                     const Gro2ContinuationCutV1& cutoff,std::function<int(int)> sync,
                     std::function<ssize_t(int,const void*,std::size_t)> write)
    :Gro2WalV1(retirement,{},Gro2WalOpenModeV1::RecoverExisting,&cutoff,
              std::move(sync),std::move(write)) {}

Gro2WalV1::Gro2WalV1(const Gro2ContinuationChainV1& chain,Gro2WalOpenModeV1 mode,
                     RotationIndex& index)
    :Gro2WalV1(chain.retirement,chain.sealed,mode,nullptr,{},{},&index) {}

Gro2WalV1::Gro2WalV1(const Gro2ContinuationChainV1& chain,Gro2WalOpenModeV1 mode)
    :Gro2WalV1(chain.retirement,chain.sealed,mode,nullptr,{},{}) {}

Gro2WalV1::Gro2WalV1(const Gro2ContinuationChainV1& chain,
                     const Gro2ContinuationCutV1& cutoff)
    :Gro2WalV1(chain.retirement,chain.sealed,Gro2WalOpenModeV1::RecoverExisting,
              &cutoff,{},{}) {}

Gro2WalV1::Gro2WalV1(const Gro2WriterRetirementV1& retirement,
                     std::span<const Gro2SealedContinuationV1> sealed,
                     Gro2WalOpenModeV1 mode,const Gro2ContinuationCutV1* cutoff,
                     std::function<int(int)> sync,
                     std::function<ssize_t(int,const void*,std::size_t)> write,
                     RotationIndex* index)
    :owner_pid_(::getpid()),
     sync_(sync ? std::move(sync) : std::function<int(int)>(::fsync)),
     write_(write ? std::move(write) :
            std::function<ssize_t(int,const void*,std::size_t)>(::write)) {
  try {
    open_continuation(retirement,sealed,mode,cutoff,index);
  } catch (...) {
    status_=Gro2WalStatusV1::IoError;
  }
  if (status_!=Gro2WalStatusV1::Ready) {
    if (descriptor_>=0) ::close(descriptor_);
    descriptor_=-1;
    continuation_.reset();
  }
}

Gro2WalV1::Gro2WalV1(Gro2ContinuationWriterV1 continuation,
                     std::function<int(int)> sync)
    :Gro2WalV1(continuation.retirement,continuation.sealed,
              Gro2WalOpenModeV1::RecoverExisting,&continuation.committed,std::move(sync),{}) {
  if (status_!=Gro2WalStatusV1::Ready) return;
  retain_cut_=std::move(continuation.retain);
  witness_=std::move(continuation.witness);
  if (static_cast<bool>(witness_)!=!continuation.retirement.snapshot.witness_path.empty() ||
      (witness_ && (!witness_->matches(continuation.committed) || !witness_->retained() ||
                    journal_bytes_.size()!=continuation.committed.active.byte_cut)) ||
      !retain_current_cut()) {
    status_=Gro2WalStatusV1::IoError;
    ::close(descriptor_);
    descriptor_=-1;
    continuation_.reset();
  }
}

Gro2WalV1::~Gro2WalV1() {
  if (descriptor_>=0) ::close(descriptor_);
}
bool Gro2WalV1::writer_context_current() const noexcept {
  if (continuation_ &&
      (runtime::HotPathIoScopeV1::active() || !continuation_->lease.owns_writer_lock()))
    return false;
  return owner_pid_==::getpid();
}
bool Gro2WalV1::path_identity_matches() const noexcept {
  return writer_context_current() && same_file(descriptor_,path_);
}
std::uint64_t Gro2WalV1::logical_base() const noexcept {
  return continuation_ ? continuation_->base : 0;
}
bool Gro2WalV1::segment_full() const noexcept {
  return continuation_ && journal_bytes_.size()==continuation_->capacity_bytes;
}
bool Gro2WalV1::matches_continuation_cut(const Gro2ContinuationCutV1& cutoff,
    const Gro2ArchiveFileIdV1& file) const noexcept {
  const auto& marker=continuation_->marker;
  const auto& active=cutoff.active;
  if (cutoff.activation_marker.device!=marker.device ||
      cutoff.activation_marker.inode!=marker.inode ||
      cutoff.logical_base!=logical_base() ||
      active.device!=file.device || active.inode!=file.inode ||
      active.byte_cut%kFrameBytes || active.byte_cut>journal_bytes_.size()) return false;

  const auto prefix=std::span(journal_bytes_).first(
      static_cast<std::size_t>(active.byte_cut));
  std::array<std::uint8_t,32> digest{};
  return (prefix.empty() || runtime::plugin_sha256_bytes_v1(prefix,digest)) &&
         digest==active.sha256;
}

std::optional<Gro2ContinuationCutV1> Gro2WalV1::capture_continuation_cut() const {
  struct stat before{},after{};
  if (!continuation_ || !healthy() || ::fstat(descriptor_,&before)!=0 ||
      sync_(descriptor_)!=0) return std::nullopt;
  const auto cutoff=continuation_cut_image();
  // Explicit captures (including seals) independently hash the entire
  // active image. A retained append uses its verified incremental digest.
  if (!cutoff || !matches_continuation_cut(*cutoff,archive_file_id(before)) ||
      !healthy() || ::fstat(descriptor_,&after)!=0 ||
      !same_snapshot(before,after)) return std::nullopt;
  return cutoff;
}

std::optional<Gro2ContinuationCutV1> Gro2WalV1::continuation_cut_image() const noexcept {
  const auto& active=continuation_->active;
  Gro2ContinuationCutV1 cutoff{continuation_->marker,logical_base(),
      {active.device,active.inode,journal_bytes_.size(),{}}};
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
  const auto& sha=continuation_->active_sha;
  if (sha.size()!=journal_bytes_.size() ||
      (!journal_bytes_.empty() && !sha.snapshot(journal_bytes_.size(),cutoff.active.sha256)))
    return std::nullopt;
#else
  // Older installed SDKs use the same canonical digest via the one-shot API.
  if (!journal_bytes_.empty() &&
      !runtime::plugin_sha256_bytes_v1(journal_bytes_,cutoff.active.sha256))
    return std::nullopt;
#endif
  return cutoff;
}

bool Gro2WalV1::retain_current_cut(ActiveAppend* closing) noexcept {
  try {
    if (retain_cut_) {
      const auto cutoff=continuation_cut_image();
      // Never carry a read across a caller-supplied retention callback.
      const bool retained=cutoff && (closing ?
          witness_ && active_read_selected() &&
              witness_->retain_active(closing->store,closing->generation,*cutoff) :
          (!witness_ || witness_->retained()) && retain_cut_(*cutoff) &&
              (!witness_ || witness_->retain(*cutoff)));
      if (retained) {
        // Start custody only after all writes, callbacks, witness advance and
        // quorum read-back. The following full WAL check reads the new cut
        // on both sides. The worker must close custody before replying.
        if (closing)
          closing->observation=active_read_custody(closing->store,closing->generation);
        if (closing && !closing->observation) quarantine_archive();
        else if (healthy()) return true;
      }
    }
  } catch (...) {
    // No storage acknowledgement escapes a failed retention callback.
  }
  if (witness_) witness_->revoke();
  status_=Gro2WalStatusV1::IoError;
  return false;
}

bool Gro2WalV1::bytes_match(const Gro2FrameV1* appended,bool sealing,
                           HistoricalFrameCapture* historical) const noexcept {
  if (verify_bytes(appended,sealing,historical)) return true;
  verification_failed_=true;
  if (witness_ && owner_pid_==::getpid() && !runtime::HotPathIoScopeV1::active())
    witness_->quarantine();
  return false;
}

bool Gro2WalV1::verify_bytes(const Gro2FrameV1* appended,bool sealing,
                            HistoricalFrameCapture* historical) const noexcept {
  struct stat before{},after{};
  const auto expected_size=journal_bytes_.size()+(appended ? kFrameBytes : 0);
  if (!path_identity_matches() || (witness_ && !witness_->retained()) ||
      ::fstat(descriptor_,&before)!=0 || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_size)!=expected_size)
    return false;
  // The cached encoding is only the expected side. Every scan reads and
  // compares all old bytes, including the final partial block.
  const auto pending=appended ? std::span<const std::uint8_t>(*appended) :
                                std::span<const std::uint8_t>{};
  if (continuation_ ? !active_matches(descriptor_,journal_bytes_,pending,read_stats_) :
                      !matches_range(descriptor_,0,journal_bytes_,&read_stats_,pending)) return false;
  // Full checks without a requested frame need the same protection. In
  // particular, an active Unknown can refer to a Ready in a sealed segment.
  // Tiered active operations keep the existing patrol without a new scan.
  std::optional<HistoricalFrameCapture> scan;
  if (continuation_) {
    try {
      if (!historical && (sealing || !active_read_selected())) historical=&scan.emplace();
      auto& active=*continuation_;
      if (!active.history.verify(active.lease.descriptor_,path_,active.marker,
              active.activation_image,static_cast<bool>(witness_),sealing,historical) ||
          before.st_nlink!=1)
        return false;
    } catch (...) {
      return false;
    }
  }
  return (!historical || historical->observation().matches()) &&
         (!witness_ || witness_->retained()) &&
         path_identity_matches() && ::fstat(descriptor_,&after)==0 &&
         before.st_size==after.st_size && same_times(before,after) &&
         (!historical || historical->observation().no_changes()) &&
         (!continuation_ || !continuation_->history.verifier.audited() || archive_audit_unchanged());
}
std::optional<Gro2PrefixCutV1> Gro2WalV1::capture_prefix_cut() const {
  struct stat before{},after{};
  if (continuation_ || !healthy() || journal_bytes_.empty() ||
      ::fstat(descriptor_,&before)!=0 || sync_(descriptor_)!=0) return std::nullopt;
  Gro2PrefixCutV1 cut{static_cast<std::uint64_t>(before.st_dev),
                     static_cast<std::uint64_t>(before.st_ino),
                     journal_bytes_.size(),{}};
  if (!runtime::plugin_sha256_bytes_v1(journal_bytes_,cut.sha256) ||
      !healthy() || ::fstat(descriptor_,&after)!=0 ||
      !same_snapshot(before,after)) return std::nullopt;
  return cut;
}

bool Gro2WalV1::matches_prefix_cut(const Gro2PrefixCutV1& cut) const {
  struct stat info{};
  if (continuation_ || status_!=Gro2WalStatusV1::Ready || !path_identity_matches() ||
      cut.byte_cut==0 || cut.byte_cut%kFrameBytes ||
      cut.byte_cut>journal_bytes_.size() ||
      ::fstat(descriptor_,&info)!=0 ||
      static_cast<std::uint64_t>(info.st_dev)!=cut.device ||
      static_cast<std::uint64_t>(info.st_ino)!=cut.inode) return false;
  std::array<std::uint8_t,32> digest;
  const auto prefix=std::span(journal_bytes_).first(
      static_cast<std::size_t>(cut.byte_cut));
  return runtime::plugin_sha256_bytes_v1(prefix,digest) &&
         digest==cut.sha256 && healthy();
}

std::optional<Gro2PrefixCheckpointV1> publish_gro2_prefix_checkpoint_v1(
    const std::filesystem::path& path,const Gro2WalV1& wal) {
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path))
    return std::nullopt;
  const auto cut=wal.capture_prefix_cut();
  if (!cut) return std::nullopt;
  Gro2PrefixCheckpointV1 receipt{path,0,0,*cut};
  const auto image=checkpoint_image(*cut);
  const auto filename=path.filename();
  const ScopedDescriptor directory(
      ::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return std::nullopt;
  const ScopedDescriptor file(::openat(directory.get(),filename.c_str(),
      O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
  const auto fd=file.get();
  struct stat snapshot{};
  if (fd<0 || ::flock(fd,LOCK_EX|LOCK_NB)!=0 ||
      !runtime::journal_write_exact_v1(fd,image.data(),image.size()) ||
      ::fstat(fd,&snapshot)!=0 || ::fsync(fd)!=0 ||
      ::fsync(directory.get())!=0 ||
      !checkpoint_matches(fd,directory.get(),filename,path,snapshot,image) ||
      !wal.matches_prefix_cut(*cut) ||
      !checkpoint_matches(fd,directory.get(),filename,path,snapshot,image))
    return std::nullopt;
  receipt.device=static_cast<std::uint64_t>(snapshot.st_dev);
  receipt.inode=static_cast<std::uint64_t>(snapshot.st_ino);
  return receipt;
}

bool verify_gro2_prefix_checkpoint_v1(const Gro2PrefixCheckpointV1& expected,
    const Gro2WalV1& wal) {
  const auto& path=expected.path;
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path))
    return false;
  const auto filename=path.filename();
  const ScopedDescriptor directory(
      ::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return false;
  const ScopedDescriptor file(::openat(directory.get(),filename.c_str(),
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  const auto fd=file.get();
  struct stat snapshot{};
  if (fd<0 || ::fstat(fd,&snapshot)!=0 || !S_ISREG(snapshot.st_mode) ||
      static_cast<std::uint64_t>(snapshot.st_dev)!=expected.device ||
      static_cast<std::uint64_t>(snapshot.st_ino)!=expected.inode ||
      ::flock(fd,LOCK_SH|LOCK_NB)!=0) return false;
  const auto image=checkpoint_image(expected.cut);
  return checkpoint_matches(fd,directory.get(),filename,path,snapshot,image) &&
         wal.matches_prefix_cut(expected.cut) &&
         checkpoint_matches(fd,directory.get(),filename,path,snapshot,image);
}

std::optional<Gro2SegmentArchiveV1> publish_gro2_segment_archive_v1(
    const std::filesystem::path& path,std::size_t segment_frames,
    const Gro2PrefixCheckpointV1& checkpoint,const Gro2WalV1& wal) {
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path) ||
      !archive_shape_valid(segment_frames,checkpoint.cut.byte_cut) ||
      !verify_gro2_prefix_checkpoint_v1(checkpoint,wal)) return std::nullopt;

  const auto prefix=std::span(wal.journal_bytes_).first(
      static_cast<std::size_t>(checkpoint.cut.byte_cut));
  const auto segment_bytes=segment_frames*kFrameBytes;
  Gro2SegmentArchiveV1 receipt{path,{},{},checkpoint.cut,segment_frames,{}};
  receipt.segments.reserve(segment_count(prefix.size(),segment_bytes));

  const ScopedDescriptor parent(
      ::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  const auto name=path.filename();
  if (parent.get()<0 || ::mkdirat(parent.get(),name.c_str(),0700)!=0)
    return std::nullopt;
  const ScopedDescriptor directory(::openat(parent.get(),name.c_str(),
      O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  struct stat opened{},named{};
  if (directory.get()<0 || ::fstat(directory.get(),&opened)!=0)
    return std::nullopt;
  receipt.directory=archive_file_id(opened);

  for (std::size_t at=0;at<prefix.size();) {
    const auto bytes=prefix.subspan(at,std::min(segment_bytes,prefix.size()-at));
    Gro2ArchiveSegmentV1 segment;
    if (!runtime::plugin_sha256_bytes_v1(bytes,segment.sha256)) return std::nullopt;
    const auto file_name=segment_name(receipt.segments.size());
    const auto id=write_archive_file(directory.get(),file_name.c_str(),bytes);
    if (!id) return std::nullopt;
    segment.file=*id;
    receipt.segments.push_back(segment);
    at+=bytes.size();
  }
  const auto catalog=archive_catalog(receipt);
  const auto id=write_archive_file(directory.get(),kArchiveCatalogName,catalog);
  if (!id) return std::nullopt;
  receipt.catalog=*id;
  if (::fsync(directory.get())!=0 || ::fsync(parent.get())!=0 ||
      !verify_gro2_prefix_checkpoint_v1(checkpoint,wal) ||
      !verify_gro2_segment_archive_v1(receipt) ||
      ::fstatat(parent.get(),name.c_str(),&named,AT_SYMLINK_NOFOLLOW)!=0 ||
      !same_identity(opened,named)) return std::nullopt;
  return receipt;
}

namespace {
// Only called after checking the complete encoded segment against its
// separately retained SHA-256. Logical offsets always name GRO2 frames.
// Callers may build only private, disposable state until this returns true.
bool replay_packed_prefix(const Gro2SegmentArchiveV1& archive,
    std::span<const std::uint8_t> bytes,const detail::HistoryBlockVisitorV1& stage) {
  if (!archive.packed_bytes || bytes.size()!=archive.packed_bytes ||
      !archive_layout_valid(archive)) return false;
  std::array<std::uint8_t,32> digest;
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
  runtime::Sha256PrefixV1 logical;
  const auto consume=[&](std::size_t offset,std::span<const std::uint8_t> block) {
    return logical.size()==offset && logical.append(block) && stage(offset,block);
  };
  return detail::visit_history_v1(bytes,archive.source.byte_cut,consume) &&
         logical.snapshot(archive.source.byte_cut,digest) && digest==archive.source.sha256;
#else
  // Compatibility with an older SDK that only supports one-shot hashing.
  const auto expanded=detail::unpack_history_v1(bytes,archive.source.byte_cut);
  return expanded && runtime::plugin_sha256_bytes_v1(*expanded,digest) &&
         digest==archive.source.sha256 && stage(0,*expanded);
#endif
}

bool verify_packed_prefix(const Gro2SegmentArchiveV1& archive,
                          std::span<const std::uint8_t> bytes) {
  return replay_packed_prefix(archive,bytes,
      [](std::size_t,std::span<const std::uint8_t>) { return true; });
}

bool archive_digest_matches(const Gro2ArchiveSegmentV1& segment,
                            std::span<const std::uint8_t> bytes) noexcept {
  std::array<std::uint8_t,32> digest;
  bool hashed{};
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const bool measure=gro2_read_metrics_enabled.load(std::memory_order_relaxed);
  const auto hash_start=measure ? std::chrono::steady_clock::now() :
                                 std::chrono::steady_clock::time_point{};
#endif
  hashed=runtime::plugin_sha256_bytes_v1(bytes,digest);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (measure) {
    const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-hash_start).count();
    if (elapsed>0) gro2_archive_hash_ns.fetch_add(
        static_cast<std::uint64_t>(elapsed),std::memory_order_relaxed);
  }
#endif
  return hashed && digest==segment.sha256;
}

template<class VisitPart,class AfterContent>
bool visit_verified_archive(const Gro2SegmentArchiveV1& expected,
    VisitPart visit,AfterContent after_content,HistoryCustody* custody=nullptr,
    std::span<const std::uint8_t> verified_prefix={},
    std::span<std::uint8_t> scratch={},int paired_source=-1) {
  const auto& path=expected.path;
  const auto cut=physical_prefix_size(expected);
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path) ||
      !archive_layout_valid(expected)) return false;
  const auto segment_bytes=expected.packed_bytes ? static_cast<std::size_t>(cut) :
                                                    expected.segment_frames*kFrameBytes;
  if (expected.segments.size()!=segment_count(cut,segment_bytes)) return false;

  const ScopedDescriptor directory(
      ::open(path.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  struct stat before{},after{},named{};
  if (directory.get()<0 || ::fstat(directory.get(),&before)!=0 ||
      !archive_file_id_matches(before,expected.directory)) return false;

  const auto catalog=archive_catalog(expected);
  struct stat catalog_snapshot{};
  if (!check_archive_file(directory.get(),kArchiveCatalogName,expected.catalog,
        catalog.size(),catalog_snapshot,[&](int fd) {
          return archive_matches(fd,catalog,false);
        },custody)) return false;

  const auto length_limit=std::min<std::uint64_t>(segment_bytes,cut);
  std::vector<std::uint8_t> local;
  if (!verified_prefix.empty() && verified_prefix.size()!=cut) return false;
  if (paired_source>=0 && (!expected.packed_bytes || expected.segments.size()!=1 ||
                           verified_prefix.size()!=cut)) return false;
  if (verified_prefix.empty() && scratch.size()<length_limit) {
    local.resize(length_limit);
    scratch=local;
  }
  std::vector<struct stat> snapshots(expected.segments.size());
  auto remaining=cut;
  for (std::size_t index=0;index<expected.segments.size();++index) {
    const auto& segment=expected.segments[index];
    const auto name=segment_name(index);
    const auto length=static_cast<std::size_t>(
        std::min<std::uint64_t>(segment_bytes,remaining));
    if (!verified_prefix.empty()) {
      const auto reference=verified_prefix.subspan(cut-remaining,length);
      if (!check_archive_file(directory.get(),name.c_str(),segment.file,length,
            snapshots[index],[&](int fd) {
              if (paired_source>=0)
                return history_pair_matches(paired_source,fd,reference) && visit(0,reference);
              return archive_matches(fd,reference,true) && visit(cut-remaining,reference);
            },custody)) return false;
      remaining-=length;
      continue;
    }
    const auto segment_matches=[&](std::span<const std::uint8_t> bytes) {
      return archive_digest_matches(segment,bytes) && visit(cut-remaining,bytes);
    };
    if (!read_archive_file(directory.get(),name.c_str(),segment.file,
                           scratch.first(length),snapshots[index],
                           segment_matches,custody)) return false;
    remaining-=length;
  }
  if (!after_content()) return false;
  // Catch changes to earlier files while later segment contents were read.
  for (std::size_t index=0;index<snapshots.size();++index) {
    const auto name=segment_name(index);
    if (!archive_entry_matches(directory.get(),name.c_str(),snapshots[index]))
      return false;
    if (custody) custody->record(path/name,snapshots[index]);
  }
  if (!archive_entry_matches(directory.get(),kArchiveCatalogName,catalog_snapshot) ||
      ::fstat(directory.get(),&after)!=0 || !same_snapshot(before,after) ||
      ::lstat(path.c_str(),&named)!=0 || !S_ISDIR(named.st_mode) ||
      !same_snapshot(after,named)) return false;
  if (custody) {
    custody->record(path/kArchiveCatalogName,catalog_snapshot);
    custody->record(path,after);
  }
  return true;
}

template<class VisitPart,class BeforeRecheck>
bool visit_verified_split(const Gro2SplitSnapshotV1& expected,
    VisitPart visit,BeforeRecheck before_recheck,HistoryCustody* custody=nullptr,
    std::span<const std::uint8_t> verified_prefix={},
    std::span<std::uint8_t> scratch={},int paired_source=-1) {
  const auto& archive=expected.archive;
  const auto& path=expected.continuation_path;
  const auto cut=physical_prefix_size(archive);
  const auto size=expected.continuation_bytes;
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path) ||
      !valid_checkpoint_path(expected.source_path) ||
      !split_layout_valid(expected) || size%kFrameBytes ||
      size>archive.segment_frames*kFrameBytes ||
      cut>std::numeric_limits<std::uint64_t>::max()-size) return false;
  const ScopedDescriptor directory(
      ::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return false;
  const auto name=path.filename();
  struct stat snapshot{},named{};
  const auto read_continuation=[&] {
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    return read_archive_file(directory.get(),name.c_str(),expected.continuation.file,
        bytes,snapshot,[&](std::span<const std::uint8_t> part) {
          std::array<std::uint8_t,32> digest{};
          if (!part.empty() && !runtime::plugin_sha256_bytes_v1(part,digest))
            return false;
          return digest==expected.continuation.sha256 && visit(cut,part);
        },custody) && before_recheck();
  };
  if ((paired_source>=0 && size) ||
      !visit_verified_archive(archive,visit,read_continuation,custody,verified_prefix,scratch,
                              paired_source) ||
      !archive_entry_matches(directory.get(),name.c_str(),snapshot) ||
      ::lstat(path.c_str(),&named)!=0 || !S_ISREG(named.st_mode) ||
      !same_snapshot(snapshot,named)) return false;
  if (custody) custody->record(path,snapshot);
  return true;
}

template<class AfterContent,class VisitPart>
bool split_matches_locked_source(const Gro2SplitSnapshotV1& snapshot,int source,
    AfterContent after_content,VisitPart visit,HistoryCustody* custody=nullptr,
    std::span<const std::uint8_t> verified_prefix={},
    std::span<std::uint8_t> scratch={}) {
  const auto cut=physical_prefix_size(snapshot.archive);
  const auto tail=snapshot.continuation_bytes;
  if (!split_layout_valid(snapshot) ||
      tail>snapshot.archive.segment_frames*kFrameBytes ||
      cut>std::numeric_limits<std::uint64_t>::max()-tail) return false;
  struct stat before{},after{};
  if (!same_file(source,snapshot.source_path) ||
      ::fstat(source,&before)!=0 || before.st_size<0 || before.st_nlink!=1 ||
      static_cast<std::uint64_t>(before.st_size)!=cut+tail ||
      archive_file_id(before).device!=snapshot.archive.source.device ||
      archive_file_id(before).inode!=snapshot.archive.source.inode ||
      (custody && !custody->watch(source))) return false;
  // Bound the extra source comparison buffer independently of archive
  // geometry. Expose a part only after every byte matches the locked source.
  const auto exact_source=[&](std::uint64_t offset,std::span<const std::uint8_t> part) {
    return matches_range(source,offset,part) && visit(offset,part);
  };
  // The paired visitor compares both files before exposing bytes. No
  // separate tail is allowed here. Cold and unpacked scans stay serial.
  const bool paired=history_reader && !tail && snapshot.archive.packed_bytes &&
                    verified_prefix.size()==cut;
  const bool matched=paired ?
      visit_verified_split(snapshot,visit,after_content,custody,verified_prefix,scratch,source) :
      visit_verified_split(snapshot,exact_source,after_content,custody,verified_prefix,scratch);
  if (!matched ||
      !same_file(source,snapshot.source_path) || ::fstat(source,&after)!=0 ||
      !same_snapshot(before,after) || after.st_nlink!=1) return false;
  if (custody) custody->record(snapshot.source_path,after);
  return true;
}

template<class AfterContent>
bool split_matches_locked_source(const Gro2SplitSnapshotV1& snapshot,int source,
    AfterContent after_content) {
  return split_matches_locked_source(snapshot,source,after_content,
      [](std::uint64_t,std::span<const std::uint8_t>) { return true; });
}

bool split_matches_locked_source(const Gro2SplitSnapshotV1& snapshot,int source) {
  return split_matches_locked_source(snapshot,source,[] { return true; });
}

std::filesystem::path continuation_seal_path(std::filesystem::path path) {
  path+=".g2r";
  return path;
}

std::optional<ContinuationSealImage> continuation_seal_image(
    const Gro2SealedContinuationV1& sealed) noexcept {
  const auto cut=encode_cut_record(sealed.cut);
  if (!cut) return std::nullopt;
  ContinuationSealImage image{'G','2','R','1'};
  std::copy(cut->begin(),cut->end(),image.begin()+8);
  std::size_t offset=8+cut->size();
  for (const auto value:{sealed.marker.device,sealed.marker.inode})
    for (int shift=56;shift>=0;shift-=8)
      image[offset++]=static_cast<std::uint8_t>(value>>shift);
  return image;
}

std::optional<WriterRetirementImage> continuation_binding(
    const WriterRetirementImage& root,const ContinuationSealImage& prior) noexcept {
  std::array<std::uint8_t,WriterRetirementImage{}.size()+ContinuationSealImage{}.size()> input;
  std::copy(root.begin(),root.end(),input.begin());
  std::copy(prior.begin(),prior.end(),input.begin()+root.size());
  std::array<std::uint8_t,32> digest;
  if (!runtime::plugin_sha256_bytes_v1(input,digest)) return std::nullopt;
  WriterRetirementImage binding{};
  std::copy(digest.begin(),digest.end(),binding.begin()+8);
  return binding;
}

struct SealedHistory {
  std::vector<SealedGeneration> generations;
  WriterRetirementImage next_binding;
};

std::optional<SealedHistory> prepare_sealed_history(const Gro2WriterRetirementV1& retirement,
    const WriterRetirementImage& root,std::span<const Gro2SealedContinuationV1> sealed,
    std::vector<SealedGeneration> prior={}) {
  SealedHistory expected{std::move(prior),root};
  if (!expected.generations.empty()) {
    if (expected.generations.size()!=sealed.size()-1) return std::nullopt;
    const auto binding=continuation_binding(root,expected.generations.back().seal);
    if (!binding) return std::nullopt;
    expected.next_binding=*binding;
  } else expected.generations.reserve(sealed.size());
  const auto frames=active_frame_limit(retirement.snapshot);
  const auto source=retirement.snapshot.source_path.filename();
  for (auto index=expected.generations.size();index<sealed.size();++index) {
    const auto& segment=sealed[index];
    const auto& cut=segment.cut;
    const auto seal=continuation_seal_image(segment);
    const auto next_binding=seal ? continuation_binding(root,*seal) : std::nullopt;
    if (!next_binding) return std::nullopt;
    const auto name=gro2_continuation_path_v1(source,index);
    const auto activation=continuation_activation_image(expected.next_binding,retirement.marker,
        cut.activation_marker,{cut.active.device,cut.active.inode},frames,index>0);
    expected.generations.push_back(
        {segment,name,retirement_marker(name),continuation_seal_path(name),activation,*seal});
    expected.next_binding=*next_binding;
  }
  return expected;
}

template<class Visit>
bool visit_verified_sealed(const Gro2SplitSnapshotV1& snapshot,
    std::span<const SealedGeneration> sealed,Visit visit,
    HistoryCustody* custody=nullptr,
    std::span<const std::uint8_t> trusted_seals={},
    std::span<std::uint8_t> scratch={}) {
  if (sealed.empty()) return trusted_seals.empty();
  const auto capacity=active_frame_limit(snapshot)*kFrameBytes;
  if (!capacity || trusted_seals.size()%capacity) return false;
  const auto retained=trusted_seals.size()/capacity;
  if (retained>sealed.size()) return false;
  const auto parent=snapshot.source_path.parent_path();
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return false;
  std::vector<std::uint8_t> local;
  if (retained<sealed.size() && scratch.size()<capacity) {
    local.resize(capacity);
    scratch=local;
  }
  std::vector<struct stat> snapshots(sealed.size());
  auto base=snapshot.archive.source.byte_cut+snapshot.continuation_bytes;
  const auto markers_match=[&](const SealedGeneration& segment,
                               HistoryCustody* remember) {
    return retirement_marker_matches(directory.get(),segment.activation_name,
               parent,segment.receipt.cut.activation_marker,segment.activation,remember) &&
           retirement_marker_matches(directory.get(),segment.seal_name,
               parent,segment.receipt.marker,segment.seal,remember);
  };
  for (std::size_t index=0;index<sealed.size();++index) {
    const auto& segment=sealed[index];
    const auto& cut=segment.receipt.cut;
    if (cut.logical_base!=base || cut.active.byte_cut!=capacity ||
        base>std::numeric_limits<std::uint64_t>::max()-capacity ||
        !markers_match(segment,nullptr)) return false;
    const Gro2ArchiveFileIdV1 id{cut.active.device,cut.active.inode};
    if (index<retained) {
      const auto reference=trusted_seals.subspan(index*capacity,capacity);
      if (!check_archive_file(directory.get(),segment.name.c_str(),id,capacity,
            snapshots[index],[&](int fd) {
              if (history_reader)
                return history_reader->seal(fd,reference) && visit(base,reference);
              return archive_matches(fd,reference,false) && visit(base,reference);
            },custody)) return false;
    } else if (!read_archive_file(directory.get(),segment.name.c_str(),id,
          scratch.first(capacity),snapshots[index],[&](std::span<const std::uint8_t> bytes) {
            std::array<std::uint8_t,32> digest;
            return runtime::plugin_sha256_bytes_v1(bytes,digest) &&
                   digest==cut.active.sha256 && visit(base,bytes);
          },custody)) return false;
    if (snapshots[index].st_nlink!=1) return false;
    base+=capacity;
  }
  for (std::size_t index=0;index<sealed.size();++index) {
    const auto& segment=sealed[index];
    if (!markers_match(segment,custody) ||
        !archive_entry_matches(directory.get(),segment.name.c_str(),snapshots[index])) return false;
    if (custody) custody->record(parent/segment.name,snapshots[index]);
  }
  return true;
}

bool entry_absent(int directory,const std::filesystem::path& name) noexcept {
  struct stat info{};
  return ::fstatat(directory,name.c_str(),&info,AT_SYMLINK_NOFOLLOW)!=0 &&
         errno==ENOENT;
}
} // namespace

void Gro2WalV1::open_continuation(const Gro2WriterRetirementV1& retirement,
    std::span<const Gro2SealedContinuationV1> sealed,
    Gro2WalOpenModeV1 mode,const Gro2ContinuationCutV1* cutoff,RotationIndex* index) {
  if (mode!=Gro2WalOpenModeV1::CreateNew &&
      mode!=Gro2WalOpenModeV1::RecoverExisting) return;
  auto lease=Gro2SplitWriterLeaseV1::acquire(retirement,
      index ? std::span<const std::uint8_t>(index->images.prefix) : std::span<const std::uint8_t>{});
  if (!lease) return;
  const auto& snapshot=retirement.snapshot;
  const auto parent=snapshot.source_path.parent_path();
  const auto retirement_image=writer_retirement_image(snapshot);
  if (!retirement_image) return;
  const auto original=snapshot.archive.source.byte_cut+snapshot.continuation_bytes;
  const auto frames=active_frame_limit(snapshot);
  const auto capacity=frames*kFrameBytes;
  if (sealed.size()>(std::numeric_limits<std::uint64_t>::max()-original)/capacity) return;
  // The manifest checked all prior receipts before moving the old writer
  // and rechecked the tip after the successor callback. Extend only its tail.
  if (index && (sealed.empty() || index->history.size()!=sealed.size()-1)) return;
  auto expected=prepare_sealed_history(retirement,*retirement_image,sealed,
      index ? std::move(index->history) : std::vector<SealedGeneration>{});
  const std::span<const std::uint8_t> prior_seals=index ?
      std::span(index->images.seals) : std::span<const std::uint8_t>{};
  if (!expected || !visit_verified_sealed(snapshot,expected->generations,
          [](std::uint64_t,std::span<const std::uint8_t>) { return true; },
          nullptr,prior_seals)) return;
  const auto base=original+sealed.size()*static_cast<std::uint64_t>(capacity);
  if (base>std::numeric_limits<std::uint64_t>::max()-capacity) return;

  path_=gro2_continuation_path_v1(snapshot.source_path,sealed.size());
  const auto name=path_.filename();
  const auto marker_name=retirement_marker(name);
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return;
  const bool creating=mode==Gro2WalOpenModeV1::CreateNew;
  struct stat marker_info{},file_info{};
  const auto seal_name=continuation_seal_path(name);
  if (::fstatat(directory.get(),seal_name.c_str(),&marker_info,AT_SYMLINK_NOFOLLOW)==0) {
    status_=Gro2WalStatusV1::Retired;
    return;
  }
  if (errno!=ENOENT || (creating && !entry_absent(directory.get(),name))) return;
  const int marker_flags=creating ? O_WRONLY|O_CREAT|O_EXCL : O_RDONLY;
  const ScopedDescriptor marker(::openat(directory.get(),marker_name.c_str(),
      marker_flags|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600));
  if (marker.get()<0 || ::fstat(marker.get(),&marker_info)!=0 ||
      !S_ISREG(marker_info.st_mode) || marker_info.st_nlink!=1) return;
  // The durable, empty marker first denies monolithic startup at this name.
  if (creating && (::fsync(marker.get())!=0 || ::fsync(directory.get())!=0))
    return;

  const int file_flags=creating ? O_RDWR|O_CREAT|O_EXCL : O_RDWR;
  ScopedDescriptor file(::openat(directory.get(),name.c_str(),
      file_flags|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600));
  if (file.get()<0 || !same_file(file.get(),path_) ||
      ::flock(file.get(),LOCK_EX|LOCK_NB)!=0 ||
      ::fstat(file.get(),&file_info)!=0 || file_info.st_nlink!=1) return;
  const auto marker_id=archive_file_id(marker_info);
  const auto active_id=archive_file_id(file_info);
  const auto activation=continuation_activation_image(expected->next_binding,
      retirement.marker,marker_id,active_id,frames,!sealed.empty());
  if (creating) {
    if (file_info.st_size!=0 || ::fsync(file.get())!=0 || ::fsync(directory.get())!=0 ||
        !runtime::journal_write_exact_v1(marker.get(),activation.data(),activation.size()) ||
        ::fchmod(marker.get(),0400)!=0 || ::fsync(marker.get())!=0) return;
  } else {
    if (!retirement_marker_matches(directory.get(),marker_name,parent,marker_id,activation) ||
        ::fsync(marker.get())!=0 || ::fsync(directory.get())!=0) return;
  }
  using Mode=Gro2HistoryVerifierV1::Mode;
  const auto mode_for_history=!snapshot.quorum.cluster_id ? Mode::Full :
      snapshot.quorum.reserved_append ? Mode::NotifiedFull :
      snapshot.quorum.archive_window_ms ? Mode::Patrol : Mode::WatchedFull;
  // Construct in place. Neither the observation nor its generation can move.
  continuation_.reset(new ActiveContinuation{
      {retirement,std::move(expected->generations),*retirement_image,
       {sealed.size(),mode_for_history}},
      std::move(*lease),marker_id,active_id,activation,base,capacity});
  descriptor_=file.release();
  recover(cutoff,index);
}

int Gro2WalV1::archive_notification_fd() const noexcept {
  return continuation_ ? continuation_->history.verifier.notification_fd() : -1;
}

void Gro2WalV1::block_archive_reopen() noexcept {
  if (witness_) witness_->block_reopen();
}

void Gro2WalV1::quarantine_archive() noexcept {
  if (witness_) witness_->quarantine();
  status_=Gro2WalStatusV1::IoError;
}

bool Gro2WalV1::audit_archive(std::uint64_t generation,std::uint64_t& payload,
    std::chrono::steady_clock::time_point deadline) {
  if (!continuation_ || !witness_ || status_!=Gro2WalStatusV1::Ready) return false;
  auto& active=*continuation_;
  const auto& snapshot=active.history.retirement.snapshot;
  active.history.verifier.full_read();
  if (!snapshot.quorum.archive_window_ms || active.history.sealed.size()!=generation ||
      !snapshot.archive.packed_bytes || snapshot.continuation_bytes) return false;
  // No valid logical frame has this offset. Reuse the full two-copy and
  // seal-chain verifier and retain its file identities only after all checks.
  HistoricalFrameCapture audit{};
  const auto cut=continuation_cut_image();
  if (!cut || !witness_->matches(*cut) || !verify_bytes(nullptr,false,&audit) ||
      audit.found || !witness_->matches(*cut) ||
      !active.history.verifier.renew(generation,deadline,std::move(audit.custody)))
    return false;
  // Only the caller can publish an idle audit fault, under the parent fence.
  witness_->audit_until(deadline);
  payload=2*snapshot.archive.packed_bytes+active.base-snapshot.archive.source.byte_cut;
  return true;
}

bool Gro2WalV1::select_archive_check(std::uint64_t generation,
    std::uint64_t plan,bool allow_tiered) noexcept {
  if (!continuation_ || !witness_ || status_!=Gro2WalStatusV1::Ready) return false;
  auto& active=*continuation_;
  active.history.verifier.full_read();
  if (!allow_tiered) return active.history.verifier.select(generation,false,active.base,{});
  // The whole plan/token index came from canonical replay or verified live
  // rotation. Only this writer advances it, and a failed advance stops it.
  // Never infer absence from a cache limited to the current segment.
  const auto cut=continuation_cut_image();
  if (!cut || !witness_->matches(*cut) ||
      entries_.size()!=ready_risk_tokens_.size()+appended_risk_tokens_.size())
    return false;
  const auto found=entries_.find(plan);
  const auto offset=found==entries_.end() ? std::nullopt :
      std::optional<std::uint64_t>(found->second.ready_offset);
  return active.history.verifier.select(generation,true,active.base,offset);
}

bool Gro2WalV1::archive_audit_unchanged() const noexcept {
  return continuation_ && continuation_->history.verifier.unchanged();
}

bool Gro2WalV1::active_read_selected() const noexcept {
  return continuation_ && continuation_->history.verifier.active_only();
}

bool Gro2WalV1::ActiveRead::matches(const ActiveRead& other) const noexcept {
  return generation==other.generation && same_cut(cut,other.cut) &&
         same_snapshot(wal,other.wal) && same_snapshot(store,other.store);
}

std::optional<Gro2WalV1::ActiveRead> Gro2WalV1::active_read_custody(
    const Gro2ContinuationCutStoreV1& store,std::uint64_t generation) const noexcept {
  if (!continuation_ || !continuation_->history.verifier.audited() || !witness_ ||
      generation!=continuation_->history.sealed.size() || status_!=Gro2WalStatusV1::Ready ||
      store.failed_ || !store.lifetime_ || store.owner_pid_!=owner_pid_ ||
      !writer_context_current()) return std::nullopt;
  // Keep the separate source lease above. For the active WAL, the common
  // check already compares the descriptor and name against the expected
  // inode, length and timestamps at each end of this observation.
  const auto expected=continuation_cut_image();
  if (!expected || !same_cut(*expected,store.latest_)) return std::nullopt;
  ActiveRead stamp{generation,*expected};
  if (!capture_custody(descriptor_,path_,continuation_->active,journal_bytes_.size(),stamp.wal) ||
      !capture_custody(store.descriptor_,store.receipt_.path,store.receipt_.file,
                       store.bytes_.size(),stamp.store) ||
      !archive_audit_unchanged()) return std::nullopt;
  return stamp;
}

bool Gro2WalV1::ActiveContinuation::LocalHistory::verify(int source,
    const std::filesystem::path& path,Gro2ArchiveFileIdV1 marker,
    const ContinuationActivationImage& activation,bool witnessed,bool sealing,
    HistoricalFrameCapture* historical) {
  const auto& snapshot=retirement.snapshot;
  const auto parent=snapshot.source_path.parent_path();
  const auto retired_name=retirement_marker(snapshot.source_path.filename());
  const auto name=path.filename();
  const auto active_name=retirement_marker(name);
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return false;
  const auto markers_match=[&](HistoryCustody* remember) {
    return (sealing || entry_absent(directory.get(),continuation_seal_path(name))) &&
           retirement_marker_matches(directory.get(),retired_name,parent,
               retirement.marker,retirement_image,remember) &&
           retirement_marker_matches(directory.get(),active_name,parent,
               marker,activation,remember);
  };
  // Active bytes, the live witness and the exact cut are still observed on
  // this request. Stamps here can revoke a prior audit but never establish it.
  if (verifier.active_only() && !historical && !sealing) {
    if (!markers_match(nullptr) || !verifier.confirm())
      return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    count_lookup(gro2_tiered_checks);
#endif
    return true;
  }
  // Part bytes have already matched the locked source or the sealed digest.
  const auto capture_part=[&](std::uint64_t offset,std::span<const std::uint8_t> part) {
    if (historical && !offset && snapshot.archive.packed_bytes) {
      // Physical encoding can exceed logical size for small prefixes. A
      // target at the first sealed offset belongs to that segment only.
      if (historical->offset>=snapshot.archive.source.byte_cut) return true;
      // A retained reference was fully decoded at recovery. A cold visit
      // must validate every logical frame before extracting any one of them.
      if (historical->found || historical->offset%kFrameBytes ||
          (images.prefix.size()!=snapshot.archive.packed_bytes &&
           !verify_packed_prefix(snapshot.archive,part))) return false;
      const auto frame=detail::extract_verified_history_frame_v1(
          part,snapshot.archive.source.byte_cut,historical->offset/kFrameBytes);
      if (!frame) return false;
      historical->frame=*frame;
      historical->found=true;
      return true;
    }
    if (!historical || historical->offset<offset) return true;
    const auto within=historical->offset-offset;
    if (within>=part.size()) return true;
    if (historical->found || part.size()-within<historical->frame.size()) return false;
    std::copy_n(part.data()+within,historical->frame.size(),historical->frame.data());
    historical->found=true;
    return true;
  };
  if (historical && witnessed) historical->continuous=verifier.start_scan();
  auto* const custody=historical ? &historical->observation() : nullptr;
  if (custody && !sealing) custody->require_absent(continuation_seal_path(path));
  const auto sealed_history_matches=[&] {
    // All archived payload callbacks have returned before the sealed visit.
    return visit_verified_sealed(snapshot,sealed,capture_part,custody,
                                 images.seals,scratch);
  };
  struct stat before{},after{};
  return ::fstat(source,&before)==0 && markers_match(nullptr) &&
         split_matches_locked_source(snapshot,source,sealed_history_matches,capture_part,custody,
                                     images.prefix,scratch) &&
         markers_match(custody) &&
         ::fstat(source,&after)==0 && same_snapshot(before,after);
}

std::optional<Gro2SealedContinuationV1> seal_gro2_continuation_v1(
    const Gro2ContinuationCutStoreV1& store,Gro2WalV1& wal) {
  if (runtime::HotPathIoScopeV1::active() || !wal.segment_full() ||
      (!wal.continuation_->history.retirement.snapshot.witness_path.empty() &&
       (!wal.witness_ || !wal.witness_->retained()))) return std::nullopt;
  const auto cut=wal.capture_continuation_cut();
  if (!cut || (wal.witness_ && !wal.witness_->retained())) return std::nullopt;
  const auto retained=store.latest();
  if (!retained || !same_cut(*cut,*retained)) return std::nullopt;

  const auto parent=wal.path_.parent_path();
  const auto name=continuation_seal_path(wal.path_.filename());
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return std::nullopt;
  const auto& active=*wal.continuation_;
  const auto next=gro2_continuation_path_v1(
      active.history.retirement.snapshot.source_path.filename(),active.history.sealed.size()+1);
  // Preserve the full writer if the successor names cannot be opened here.
  if (!entry_absent(directory.get(),next) ||
      !entry_absent(directory.get(),retirement_marker(next)) ||
      !entry_absent(directory.get(),continuation_seal_path(next))) return std::nullopt;
  // A stale term or a quarantined namespace may not create even a seal.
  if (wal.witness_ &&
      !wal.witness_->prepare(detail::Gro2QuorumHeadV1::Change::Rotate,{})) return std::nullopt;
  const ScopedDescriptor marker(::openat(directory.get(),name.c_str(),
      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
  if (marker.get()<0) {
    if (errno==EEXIST) wal.status_=Gro2WalStatusV1::Retired;
    return std::nullopt;
  }
  wal.status_=Gro2WalStatusV1::Retired;
  struct stat info{};
  if (::fstat(marker.get(),&info)!=0) return std::nullopt;
  const Gro2SealedContinuationV1 sealed{*cut,archive_file_id(info)};
  const auto image=continuation_seal_image(sealed);
  if (!image || ::fsync(marker.get())!=0 || ::fsync(directory.get())!=0 ||
      !runtime::journal_write_exact_v1(marker.get(),image->data(),image->size()) ||
      ::fchmod(marker.get(),0400)!=0 || ::fsync(marker.get())!=0 ||
      !wal.bytes_match(nullptr,/*sealing=*/true) ||
      !retirement_marker_matches(directory.get(),name,parent,sealed.marker,*image))
    return std::nullopt;
  const auto current=store.latest();
  return current && same_cut(*cut,*current) ? std::optional(sealed) : std::nullopt;
}

std::optional<Gro2SealedContinuationV1> recover_gro2_continuation_seal_v1(
    const Gro2ContinuationChainV1& chain,const Gro2ContinuationCutStoreV1& store) {
  return Gro2ContinuationManifestV1::recover_seal(chain,store,nullptr);
}

std::optional<Gro2SealedContinuationV1> Gro2ContinuationManifestV1::recover_seal(
    const Gro2ContinuationChainV1& chain,const Gro2ContinuationCutStoreV1& store,
    Gro2WalV1::RotationIndex* reuse) {
  const auto cut=store.latest();
  if (!cut) return std::nullopt;
  const auto& retirement=chain.retirement;
  const auto& snapshot=retirement.snapshot;
  // Only a live, single-segment packed handoff can lend a reference.
  // Rehash it against the catalog in this lease and independently read
  // both files in full. Cold recovery still obtains its own reference.
  using View=std::span<const std::uint8_t>;
  const View prefix=reuse ? View(reuse->images.prefix) : View{};
  const bool paired=history_reader && !prefix.empty() && !snapshot.continuation_bytes &&
      snapshot.archive.packed_bytes && snapshot.archive.segments.size()==1;
  const auto lease=paired ? Gro2SplitWriterLeaseV1::acquire(retirement,prefix,true)
                          : acquire_gro2_split_writer_v1(retirement);
  const auto image=lease ? writer_retirement_image(snapshot) : std::nullopt;
  if (!image) return std::nullopt;
  const auto parent=snapshot.source_path.parent_path();
  const auto name=continuation_seal_path(
      gro2_continuation_path_v1(snapshot.source_path.filename(),chain.sealed.size()));
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return std::nullopt;
  const ScopedDescriptor marker(::openat(directory.get(),name.c_str(),
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  struct stat info{};
  if (marker.get()<0 || ::fstat(marker.get(),&info)!=0 ||
      !S_ISREG(info.st_mode) || info.st_nlink!=1) return std::nullopt;
  const Gro2SealedContinuationV1 sealed{*cut,archive_file_id(info)};
  auto history=chain.sealed;
  history.push_back(sealed);
  const auto expected=prepare_sealed_history(retirement,*image,history);
  if (!expected) return std::nullopt;
  // The initial lease independently verifies both physical prefix copies
  // against the archive digest. After fsync and on successor acquisition,
  // compare every byte again against the manifest-bound reference.
  const auto prior=[&]() -> View { return reuse ? View(reuse->images.seals) : View{}; };
  const auto width=active_frame_limit(snapshot)*kFrameBytes;
  const auto old=prior().size();
  // Only the contiguous tail may extend the image. Budget for both the
  // existing allocation and its replacement while growing the vector.
  std::span<std::uint8_t> tail;
  if (reuse && width && old%width==0 && old/width==chain.sealed.size()) {
    const auto available=kMaxPackedBytes-std::min(kMaxPackedBytes,reuse->images.prefix.capacity());
    if (old+width<=available && reuse->images.seals.capacity()<=available-old-width) {
      auto& seals=reuse->images.seals;
      seals.reserve(old+width);
      if (seals.capacity()>available) return std::nullopt;
      seals.resize(old+width);
      tail=std::span(seals).subspan(old);
    }
  }
  // Only the original prefix is trusted on the first pass. The last file
  // is read and hashed directly into disjoint scratch in this one-shot
  // handoff. A failed pass discards the entire handoff before staging.
  const auto accept=[](std::uint64_t,View) { return true; };
  if (!visit_verified_sealed(snapshot,expected->generations,accept,nullptr,
                             prior().first(old),tail)) return std::nullopt;
  const auto after_sync=[&] {
    return visit_verified_sealed(snapshot,expected->generations,accept,nullptr,prior());
  };
  if (::fsync(marker.get())!=0 || ::fsync(directory.get())!=0 ||
      !split_matches_locked_source(snapshot,lease->descriptor_,after_sync,accept,nullptr,prefix) ||
      !retirement_marker_matches(directory.get(),retirement_marker(snapshot.source_path.filename()),
                                 parent,retirement.marker,*image)) return std::nullopt;
  const auto current=store.latest();
  return current && same_cut(*cut,*current) ? std::optional(sealed) : std::nullopt;
}

namespace {
using ManifestDigest=std::array<std::uint8_t,32>;
constexpr std::size_t kManifestCutOffset=96;
constexpr std::size_t kManifestSealOffset=kManifestCutOffset+ContinuationCutRecord{}.size();
constexpr std::size_t kManifestDigestOffset=kManifestSealOffset+ContinuationSealImage{}.size();
using ManifestRecord=std::array<std::uint8_t,kManifestDigestOffset+ManifestDigest{}.size()>;
using ManifestRecordView=std::span<const std::uint8_t,ManifestRecord{}.size()>;

std::optional<ManifestDigest> manifest_root_binding(const Gro2WriterRetirementV1& retirement) {
  const auto& snapshot=retirement.snapshot;
  const auto base=snapshot.archive.source.byte_cut;
  if (!split_layout_valid(snapshot) ||
      snapshot.continuation_bytes>snapshot.archive.segment_frames*kFrameBytes ||
      base>std::numeric_limits<std::uint64_t>::max()-snapshot.continuation_bytes)
    return std::nullopt;
  const auto original=writer_retirement_image(snapshot);
  if (!original) return std::nullopt;
  std::vector<std::uint8_t> input(original->begin(),original->end());
  append_archive_integer(input,retirement.marker.device);
  append_archive_integer(input,retirement.marker.inode);
  ManifestDigest digest;
  if (!runtime::plugin_sha256_bytes_v1(input,digest)) return std::nullopt;
  return digest;
}

// G2M1 records use a domain-separated root when the manifest has a
// witness. Dropping its receipt or substituting a new witness changes every
// canonical record, even if the replacement file has identical contents.
std::optional<ManifestDigest> storage_root(
    const Gro2WriterRetirementV1& retirement,
    const Gro2ContinuationManifestReceiptV1& receipt) {
  const auto root=manifest_root_binding(retirement);
  const auto& required=retirement.snapshot.witness_path;
  if (receipt.witness.has_value()!=!required.empty() ||
      (receipt.witness && receipt.witness->path!=required)) return std::nullopt;
  if (!root || !receipt.witness) return root;
  const auto& witness=*receipt.witness;
  if (!retirement.snapshot.archive.packed_bytes ||
      !valid_checkpoint_path(witness.path) ||
      witness.path==receipt.path || witness.path==receipt.initial.path ||
      witness.path.parent_path()==retirement.snapshot.source_path.parent_path() ||
      witness.path.parent_path()==receipt.path.parent_path()) return std::nullopt;
  std::vector<std::uint8_t> domain{'G','2','H','1'};
  domain.insert(domain.end(),root->begin(),root->end());
  for (const auto* path:{&receipt.path,&witness.path}) {
    const auto& bytes=path->native();
    append_archive_integer(domain,bytes.size());
    domain.insert(domain.end(),bytes.begin(),bytes.end());
  }
  for (const auto& id:{receipt.file,witness.file}) {
    append_archive_integer(domain,id.device);
    append_archive_integer(domain,id.inode);
  }
  ManifestDigest result;
  if (!runtime::plugin_sha256_bytes_v1(domain,result)) return std::nullopt;
  return result;
}

bool separate_witness_parent(const std::filesystem::path& witness,
                             const std::filesystem::path& source) {
  struct stat storage{};
  if (::stat(source.parent_path().c_str(),&storage)!=0 || !S_ISDIR(storage.st_mode))
    return false;
  std::error_code error;
  auto ancestor=std::filesystem::canonical(witness.parent_path(),error);
  if (error || !ancestor.is_absolute()) return false;
  for (;;) {
    struct stat named{};
    if (::lstat(ancestor.c_str(),&named)!=0 || !S_ISDIR(named.st_mode) ||
        same_identity(named,storage)) return false;
    if (ancestor==ancestor.root_path()) return true;
    ancestor=ancestor.parent_path();
  }
}

std::uint64_t manifest_word(std::span<const std::uint8_t,8> bytes) noexcept {
  std::uint64_t value{};
  for (const auto byte:bytes) value=(value<<8)|byte;
  return value;
}

bool same_manifest_file(const Gro2ArchiveFileIdV1& a,const Gro2ArchiveFileIdV1& b) noexcept {
  return a.device==b.device && a.inode==b.inode;
}

bool same_manifest_store(const Gro2ContinuationCutStoreReceiptV1& a,
                         const Gro2ContinuationCutStoreReceiptV1& b) noexcept {
  return a.witnessed_tip==b.witnessed_tip && a.path==b.path &&
         same_manifest_file(a.file,b.file) && same_cut(a.initial,b.initial);
}

bool same_manifest_seal(const Gro2SealedContinuationV1& a,
                        const Gro2SealedContinuationV1& b) noexcept {
  return same_manifest_file(a.marker,b.marker) && same_cut(a.cut,b.cut);
}

std::optional<ManifestRecord> manifest_record(const ManifestDigest& root,std::size_t index,
    const ManifestDigest& prior,const Gro2ContinuationCutStoreReceiptV1& store,
    const Gro2SealedContinuationV1* sealed) {
  const auto cut=encode_cut_record(store.initial);
  if (!cut) return std::nullopt;
  ManifestRecord record{'G','2','M','1'};
  if (store.witnessed_tip) record[3]='2';
  std::copy(root.begin(),root.end(),record.begin()+8);
  std::copy(prior.begin(),prior.end(),record.begin()+48);
  std::size_t offset=40;
  for (int shift=56;shift>=0;shift-=8)
    record[offset++]=static_cast<std::uint8_t>(static_cast<std::uint64_t>(index)>>shift);
  offset=80;
  for (const auto value:{store.file.device,store.file.inode})
    for (int shift=56;shift>=0;shift-=8)
      record[offset++]=static_cast<std::uint8_t>(value>>shift);
  std::copy(cut->begin(),cut->end(),record.begin()+kManifestCutOffset);
  if (sealed) {
    const auto seal=continuation_seal_image(*sealed);
    if (!seal) return std::nullopt;
    std::copy(seal->begin(),seal->end(),record.begin()+kManifestSealOffset);
  }
  ManifestDigest digest;
  if (!runtime::plugin_sha256_bytes_v1(std::span(record).first(kManifestDigestOffset),digest))
    return std::nullopt;
  std::copy(digest.begin(),digest.end(),record.begin()+kManifestDigestOffset);
  return record;
}

bool valid_manifest_genesis(const Gro2ContinuationManifestReceiptV1& receipt,
                            const Gro2WriterRetirementV1& retirement) {
  const auto& snapshot=retirement.snapshot;
  return valid_checkpoint_path(receipt.path) &&
         receipt.initial.path==gro2_manifest_cut_path_v1(receipt.path,0) &&
         receipt.initial.initial.active.byte_cut==0 &&
         receipt.initial.initial.logical_base==
             snapshot.archive.source.byte_cut+snapshot.continuation_bytes;
}

bool manifest_successor_matches(const Gro2ContinuationCutStoreReceiptV1& previous,
    const Gro2SealedContinuationV1& seal,const Gro2ContinuationCutStoreReceiptV1& next,
    std::uint64_t capacity) noexcept {
  const auto& cut=seal.cut;
  return next.witnessed_tip==previous.witnessed_tip &&
         same_cut_segment(previous.initial,cut) && cut.active.byte_cut==capacity &&
         cut.logical_base<=std::numeric_limits<std::uint64_t>::max()-capacity &&
         next.initial.logical_base==cut.logical_base+capacity &&
         next.initial.active.byte_cut==0 &&
         !same_manifest_file(next.file,previous.file) &&
         !same_manifest_file(next.initial.activation_marker,cut.activation_marker) &&
         !same_manifest_file({next.initial.active.device,next.initial.active.inode},
                             {cut.active.device,cut.active.inode});
}

bool manifest_live_cut_matches(const Gro2ContinuationCutStoreV1& store,const Gro2WalV1& wal,
                               const Gro2ContinuationCutV1& expected) {
  const auto captured=wal.capture_continuation_cut();
  const auto retained=store.latest();
  return captured && retained && same_cut(*captured,expected) && same_cut(*retained,expected);
}
} // namespace

std::filesystem::path gro2_manifest_cut_path_v1(std::filesystem::path manifest_path,
                                               std::size_t generation) {
  constexpr std::string_view digits="0123456789abcdef";
  std::string suffix=".0000000000000000.g2c";
  auto value=static_cast<std::uint64_t>(generation);
  for (std::size_t index=16;index>0;--index) {
    suffix[index]=digits[value&0xf];
    value>>=4;
  }
  manifest_path+=suffix;
  return manifest_path;
}

std::optional<Gro2ContinuationManifestReceiptV1> publish_gro2_continuation_manifest_v1(
    const std::filesystem::path& path,const Gro2WriterRetirementV1& retirement,
    const Gro2ContinuationCutStoreReceiptV1& initial,
    const std::filesystem::path& witness_path) {
  if (runtime::HotPathIoScopeV1::active() ||
      !valid_manifest_genesis({path,{},initial},retirement) ||
      !manifest_root_binding(retirement)) return std::nullopt;
  if (witness_path!=retirement.snapshot.witness_path) return std::nullopt;
  const bool witnessed=!witness_path.empty();
  if (retirement.snapshot.quorum.reserved_append && !initial.witnessed_tip) return std::nullopt;
  if (initial.witnessed_tip && (!witnessed || retirement.snapshot.quorum.archive_window_ms))
    return std::nullopt;
  if (witnessed && (!retirement.snapshot.archive.packed_bytes ||
      !valid_checkpoint_path(witness_path) ||
      !separate_witness_parent(witness_path,retirement.snapshot.source_path) ||
      !separate_witness_parent(witness_path,path))) return std::nullopt;
  Gro2ContinuationCutStoreV1 store(initial);
  const auto cut=store.latest();
  if (!cut || (witnessed && cut->active.byte_cut)) return std::nullopt;
  Gro2WalV1 wal(retirement,*cut);
  if (!manifest_live_cut_matches(store,wal,*cut)) return std::nullopt;
  const ScopedDescriptor fd(::open(path.c_str(),
      O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
  struct stat info{};
  if (fd.get()<0 || ::flock(fd.get(),LOCK_EX|LOCK_NB)!=0 ||
      ::fstat(fd.get(),&info)!=0) return std::nullopt;
  Gro2ContinuationManifestReceiptV1 receipt{path,archive_file_id(info),initial};
  ScopedDescriptor guard(witnessed ? ::open(witness_path.c_str(),
      O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600) : -1);
  if (witnessed) {
    if (guard.get()<0 || ::flock(guard.get(),LOCK_EX|LOCK_NB)!=0 ||
        ::fstat(guard.get(),&info)!=0 || info.st_nlink!=1) return std::nullopt;
    receipt.witness=Gro2StorageWitnessReceiptV1{witness_path,archive_file_id(info)};
  }
  const auto root=storage_root(retirement,receipt);
  if (!root) return std::nullopt;
  const auto encoded=manifest_record(*root,0,{},initial,nullptr);
  if (!encoded) return std::nullopt;
  std::optional<Gro2StorageWitnessV1> witness;
  if (witnessed) {
    ManifestDigest tip;
    std::copy_n(encoded->begin()+kManifestDigestOffset,tip.size(),tip.begin());
    witness.emplace(*receipt.witness,*root,tip,0,*cut,guard,true,retirement.snapshot.quorum.reserved_append);
    if (!witness->current()) return std::nullopt;
  }
  if (!runtime::journal_write_exact_v1(fd.get(),encoded->data(),encoded->size()) ||
      ::fsync(fd.get())!=0 || !sync_parent(path) ||
      !manifest_live_cut_matches(store,wal,*cut) ||
      !custodied_file_matches(fd.get(),path,receipt.file,*encoded) ||
      (witness && !witness->current())) return std::nullopt;
  if (retirement.snapshot.quorum.cluster_id) {
    if (!witness || !(receipt.quorum_genesis=witness->provision(retirement.snapshot.quorum)) ||
        !witness->current() || !manifest_live_cut_matches(store,wal,*cut) ||
        !custodied_file_matches(fd.get(),path,receipt.file,*encoded)) return std::nullopt;
  }
  return receipt;
}

Gro2ContinuationManifestV1::Gro2ContinuationManifestV1(
    Gro2ContinuationManifestReceiptV1 receipt,Gro2WriterRetirementV1 retirement)
    :Gro2ContinuationManifestV1(std::move(receipt),std::move(retirement),-1) {}

Gro2ContinuationManifestV1::Gro2ContinuationManifestV1(
    Gro2ContinuationManifestReceiptV1 receipt,Gro2WriterRetirementV1 retirement,int inherited,
    bool audit)
    :receipt_(std::move(receipt)),selection_{{std::move(retirement),{}},receipt_.initial},
     owner_pid_(::getpid()) {
  if (runtime::HotPathIoScopeV1::active()) return;
  const auto& root=selection_.chain.retirement;
  const auto& config=root.snapshot.quorum;
  if (config.reserved_append && !receipt_.initial.witnessed_tip) return;
  if (receipt_.initial.witnessed_tip && (!receipt_.witness || config.archive_window_ms)) return;
  // A G2W4 receipt is never usable by an ordinary local writer. The only
  // non-worker opener is a scoped audit which cannot return an active handle.
  if (bool(config.cluster_id)!=bool(receipt_.quorum_genesis) ||
      (config.cluster_id && inherited<0 && !audit)) return;
  const auto binding=storage_root(root,receipt_);
  if (!binding || !valid_manifest_genesis(receipt_,root)) return;
  root_binding_=*binding;
  ScopedDescriptor fd(inherited<0 ?
      ::open(receipt_.path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK) :
      ::fcntl(inherited,F_DUPFD_CLOEXEC,4));
  struct stat info{};
  if (!same_file(fd.get(),receipt_.path) || ::flock(fd.get(),LOCK_EX|LOCK_NB)!=0 ||
      ::fstat(fd.get(),&info)!=0 || info.st_nlink!=1 ||
      !archive_file_id_matches(info,receipt_.file) || info.st_size<=0) return;
  constexpr auto record_size=ManifestRecord{}.size();
  const auto size=static_cast<std::uint64_t>(info.st_size);
  if (size%record_size || size>bytes_.max_size()) return;
  bytes_.resize(static_cast<std::size_t>(size));
  if (!read_at(fd.get(),0,bytes_)) return;
  const auto capacity=active_frame_limit(root.snapshot)*kFrameBytes;
  ManifestDigest prior{};
  for (std::size_t offset=0;offset<bytes_.size();offset+=record_size) {
    const auto index=offset/record_size;
    const ManifestRecordView image(bytes_.data()+offset,record_size);
    std::optional<Gro2SealedContinuationV1> seal;
    auto store=receipt_.initial;
    if (index>0) {
      constexpr auto cut_size=ContinuationCutRecord{}.size();
      constexpr auto seal_cut=kManifestSealOffset+8;
      constexpr auto seal_id=seal_cut+cut_size;
      const auto cut=decode_cut_record(image.subspan<kManifestCutOffset,cut_size>());
      const auto final_cut=decode_cut_record(image.subspan<seal_cut,cut_size>());
      if (!cut || !final_cut) return;
      const Gro2ArchiveFileIdV1 store_identity{
          manifest_word(image.subspan<80,8>()),manifest_word(image.subspan<88,8>())};
      const Gro2ArchiveFileIdV1 seal_identity{
          manifest_word(image.subspan<seal_id,8>()),manifest_word(image.subspan<seal_id+8,8>())};
      store={gro2_manifest_cut_path_v1(receipt_.path,index),store_identity,*cut,receipt_.initial.witnessed_tip};
      seal=Gro2SealedContinuationV1{*final_cut,seal_identity};
      if (!manifest_successor_matches(selection_.store,*seal,store,capacity)) return;
    }
    const auto canonical=manifest_record(root_binding_,index,prior,store,seal ? &*seal : nullptr);
    if (!canonical || !std::equal(image.begin(),image.end(),canonical->begin())) return;
    std::copy_n(image.begin()+kManifestDigestOffset,prior.size(),prior.begin());
    if (seal) selection_.chain.sealed.push_back(*seal);
    selection_.store=std::move(store);
  }
  if (receipt_.witness) {
    const auto& witness=*receipt_.witness;
    if (!separate_witness_parent(witness.path,root.snapshot.source_path) ||
        !separate_witness_parent(witness.path,receipt_.path)) return;
    ScopedDescriptor guard(::open(witness.path.c_str(),
        O_RDWR|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
    if (guard.get()<0 || ::flock(guard.get(),LOCK_EX|LOCK_NB)!=0) return;
    // No catch-up from either store. Even a valid complete frame ahead of
    // the witness must be reconciled out of band before reopening.
    Gro2ContinuationCutStoreV1 store(selection_.store);
    const auto latest=store.latest();
    if (!latest) return;
    const auto generation=selection_.chain.sealed.size();
    const auto active=gro2_continuation_path_v1(root.snapshot.source_path,generation);
    struct stat wal{};
    if (::lstat(active.c_str(),&wal)!=0 || !S_ISREG(wal.st_mode) ||
        wal.st_nlink!=1 || wal.st_size<0 ||
        static_cast<std::uint64_t>(wal.st_size)!=latest->active.byte_cut ||
        !archive_file_id_matches(wal,{latest->active.device,latest->active.inode})) return;
    witness_=std::make_shared<Gro2StorageWitnessV1>(
        witness,root_binding_,prior,generation,*latest,guard,false,config.reserved_append);
    if (!witness_->current()) return;
    if (config.cluster_id && !witness_->attach(config,receipt_.quorum_genesis,!audit)) return;
  }
  if (::fsync(fd.get())==0 && custodied_file_matches(fd.get(),receipt_.path,receipt_.file,bytes_))
    descriptor_=fd.release();
}

bool report_gro2_range_fault_v1(const Gro2WriterRetirementV1& retirement,
    const Gro2ContinuationManifestReceiptV1& receipt) noexcept try {
  if (runtime::HotPathIoScopeV1::active() || !receipt.quorum_genesis) return false;
  // Serialize this local notification with the final publisher. Storage
  // workers do not take the parent fence while servicing a synchronous RPC.
  const runtime::RetirementPublicationFenceV1 fence;
  // Reporting must still work when the covered paths are unreadable.
  const auto root=storage_root(retirement,receipt);
  if (!root) return false;
  if (retirement.snapshot.quorum.reserved_append) {
    auto head=detail::Gro2ReservedAppendV1::loopback(retirement.snapshot.quorum,*root);
    return head && head->fault(receipt.quorum_genesis);
  }
  auto head=detail::Gro2QuorumHeadV1::loopback(retirement.snapshot.quorum,*root);
  return head && head->fault(receipt.quorum_genesis);
} catch (...) { return false; }

bool Gro2ContinuationManifestV1::quorum_current() const noexcept {
  if (!receipt_.quorum_genesis) return healthy();
  return witness_ && witness_->quorum_current() && healthy();
}

std::uint64_t Gro2ContinuationManifestV1::quorum_transactions() const noexcept {
  return witness_ ? witness_->transactions() : 0;
}

std::optional<Gro2ContinuationManifestSelectionV1>
Gro2ContinuationManifestV1::audit_quorum_v1(const Gro2ContinuationManifestReceiptV1& receipt,
    const Gro2WriterRetirementV1& retirement) {
  if (!receipt.quorum_genesis) return std::nullopt;
  Gro2ContinuationManifestV1 audit(receipt,retirement,-1,true);
  const auto selection=audit.latest();
  if (!selection) return std::nullopt;
  Gro2ContinuationCutStoreV1 store(selection->store);
  const auto cut=store.latest();
  if (!cut || !audit.witness_matches(*cut)) return std::nullopt;
  Gro2WalV1 wal(selection->chain,*cut);
  if (!audit.quorum_current()) return std::nullopt;
  const auto active=wal.capture_continuation_cut();
  const auto latest=store.latest();
  if (!active || !same_cut(*active,*cut) || !latest || !same_cut(*latest,*cut) ||
      !audit.witness_matches(*cut)) return std::nullopt;
  return selection;
}

Gro2ContinuationManifestV1::~Gro2ContinuationManifestV1() {
  if (witness_) witness_->revoke();
  if (descriptor_>=0) ::close(descriptor_);
}

bool Gro2ContinuationManifestV1::witness_matches(
    const Gro2ContinuationCutV1& cut) const noexcept {
  return witness_ && healthy() && witness_->matches(cut);
}

bool Gro2ContinuationManifestV1::bind_store(const Gro2ContinuationCutStoreV1& store) const {
  if (!witness_ || !same_manifest_store(store.receipt_,selection_.store)) return false;
  const auto latest=store.latest();
  if (!latest || !witness_matches(*latest)) return false;
  if (!store.lifetime_) store.lifetime_=std::make_shared<const int>(0);
  if (store.receipt_.witnessed_tip) store.tip_guard_=witness_;
  const std::weak_ptr<const int> alive=store.lifetime_;
  // Single serialized owner. Destruction of this manifest first revokes
  // the witness, and the weak token fences reuse of the same store slot.
  witness_->bind([this,alive,slot=&store]() noexcept {
    return !alive.expired() && healthy() && same_manifest_store(slot->receipt_,selection_.store)
        ? slot : nullptr;
  });
  return true;
}

bool Gro2ContinuationManifestV1::bind_writer(Gro2ContinuationWriterV1& writer,
    const Gro2ContinuationCutStoreV1& store) const {
  // A pending binding or a live WAL owns the other strong reference.
  // Never install a replacement store callback underneath that writer.
  if (writer.witness || witness_.use_count()!=1 || !writer.retain ||
      !witness_matches(writer.committed) ||
      storage_root(writer.retirement,receipt_)!=root_binding_ ||
      writer.sealed.size()!=selection_.chain.sealed.size() ||
      !std::equal(writer.sealed.begin(),writer.sealed.end(),
                  selection_.chain.sealed.begin(),same_manifest_seal) ||
      !bind_store(store)) return false;
  writer.witness=witness_;
  return true;
}

bool Gro2ContinuationManifestV1::healthy() const noexcept {
  return descriptor_>=0 && owner_pid_==::getpid() &&
         !runtime::HotPathIoScopeV1::active() && !failed_ &&
         (!receipt_.witness || (witness_ && witness_->current())) &&
         custodied_file_matches(descriptor_,receipt_.path,receipt_.file,bytes_);
}

std::optional<Gro2ContinuationManifestSelectionV1> Gro2ContinuationManifestV1::latest() const {
  return healthy() ? std::optional(selection_) : std::nullopt;
}

bool Gro2ContinuationManifestV1::recover_interrupted_rotation(
    const std::function<bool(std::size_t)>& allow_successor) {
  std::optional<Gro2ContinuationCutStoreV1> store;
  std::optional<Gro2WalV1> wal;
  return recover_rotation(allow_successor,store,wal);
}

bool Gro2ContinuationManifestV1::recover_rotated_writer(
    std::optional<Gro2ContinuationCutStoreV1>& store,std::optional<Gro2WalV1>& wal,
    std::function<int(int)> sync,const std::function<bool(std::size_t)>& allow_successor,
    const Gro2SealedContinuationV1* live_seal) {
  if (!live_seal && (store || wal)) return false;
  try {
    std::optional<Gro2WalV1::RotationIndex> reuse;
    if (live_seal) {
      if (!healthy() || !wal || !store || !wal->segment_full() ||
          wal->status_!=Gro2WalStatusV1::Retired || wal->owner_pid_!=owner_pid_ ||
          !same_manifest_store(store->receipt_,selection_.store)) return false;
      auto& active=*wal->continuation_;
      const auto& prior=selection_.chain.sealed;
      const auto current=wal->continuation_cut_image();
      const auto retained=store->latest();
      if (!current || !retained || !same_cut(*current,live_seal->cut) ||
          !same_cut(*retained,*current) || storage_root(active.history.retirement,receipt_)!=root_binding_ ||
          wal->witness_!=witness_ || (witness_ && !witness_->matches(*current)) ||
          active.history.sealed.size()!=prior.size() ||
          !std::equal(active.history.sealed.begin(),active.history.sealed.end(),prior.begin(),
              [](const auto& generation,const auto& receipt) {
                return same_manifest_seal(generation.receipt,receipt);
              }) || !wal->bytes_match(nullptr,true)) return false;
      if (!active.history.retirement.snapshot.archive.packed_bytes ||
          bytes_.size()<ManifestRecord{}.size()) return false;
      ManifestDigest tip;
      std::copy_n(bytes_.end()-tip.size(),tip.size(),tip.begin());
      reuse.emplace(Gro2WalV1::RotationIndex{*live_seal,std::move(wal->entries_),
          wal->ready_versions_,std::move(wal->ready_risk_tokens_),
          std::move(wal->appended_risk_tokens_),std::move(active.history.sealed),
          std::move(active.history.images),tip,active.history.verifier.retire()});
      wal.reset();
      store.reset();
    }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1::Release);
#endif
    if (recover_rotation(allow_successor,store,wal,reuse ? &*reuse : nullptr) && wal) {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
      finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1::Commit);
#endif
      // Publication has already verified and retained this exact empty cut.
      if (sync) wal->sync_=std::move(sync);
      if (witness_ && witness_.use_count()!=1) {
        wal.reset();
        store.reset();
        return false;
      }
      wal->witness_=witness_;
      wal->retain_cut_=[slot=&store,expected=selection_.store](const Gro2ContinuationCutV1& cut) {
        return *slot && same_manifest_store((*slot)->receipt_,expected) &&
               (*slot)->retain(cut);
      };
      if (!witness_ || (store && bind_store(*store) && wal->healthy())) {
        if (!reuse || !reuse->veto || reuse->veto->no_changes()) return true;
        wal->quarantine_archive();
      }
    }
  } catch (...) {
    // Leave no usable writer or cut-store lease after an incomplete handoff.
  }
  wal.reset();
  store.reset();
  return false;
}

bool Gro2ContinuationManifestV1::recover_rotation(
    const std::function<bool(std::size_t)>& allow_successor,
    std::optional<Gro2ContinuationCutStoreV1>& next_store,
    std::optional<Gro2WalV1>& next_wal,Gro2WalV1::RotationIndex* reuse) {
  if (!healthy()) return false;
  const auto& chain=selection_.chain;
  const auto& source=chain.retirement.snapshot.source_path;
  const auto index=chain.sealed.size();
  const auto marker=continuation_seal_path(gro2_continuation_path_v1(source,index));
  struct stat info{};
  if (::lstat(marker.c_str(),&info)!=0) return errno==ENOENT;
  if (!S_ISREG(info.st_mode) || (allow_successor && !allow_successor(index+1)))
    return false;

  // A callback may have advanced the manifest. A count alone cannot bind
  // the carried plan/Unknown and risk-token indexes to this generation.
  if (reuse && (reuse->history.size()!=chain.sealed.size() ||
      bytes_.size()<ManifestRecord{}.size() ||
      !std::equal(reuse->manifest_tip.begin(),reuse->manifest_tip.end(),
                  bytes_.end()-reuse->manifest_tip.size()) || !healthy() ||
      (witness_ && !witness_->matches(reuse->seal.cut)))) return false;
  Gro2ContinuationCutStoreV1 previous_store(selection_.store);
  const auto sealed=recover_seal(chain,previous_store,reuse);
  if (!sealed || (reuse && !same_manifest_seal(reuse->seal,*sealed))) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1::Recover);
#endif
  auto candidate=stage_successor(*sealed,next_store,next_wal,reuse);
  if (!candidate) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  finish_gro2_rotation_phase_v1(Gro2RotationPhaseV1::Stage);
#endif
  return commit_successor(std::move(*candidate),previous_store,*next_store,*next_wal,
                          reuse && reuse->veto ? &*reuse->veto : nullptr);
}

std::optional<Gro2ContinuationManifestSelectionV1> Gro2ContinuationManifestV1::stage_successor(
    const Gro2SealedContinuationV1& sealed,
    std::optional<Gro2ContinuationCutStoreV1>& next_store,
    std::optional<Gro2WalV1>& next_wal,Gro2WalV1::RotationIndex* reuse) const {
  const auto& chain=selection_.chain;
  const auto& source=chain.retirement.snapshot.source_path;
  const auto index=chain.sealed.size();
  struct stat info{};
  auto successor=chain;
  successor.sealed.push_back(sealed);
  const auto wal_path=gro2_continuation_path_v1(source,index+1);
  const auto cut_path=gro2_manifest_cut_path_v1(receipt_.path,index+1);

  const bool wal_exists=::lstat(wal_path.c_str(),&info)==0;
  if (!wal_exists) {
    if (errno!=ENOENT) return std::nullopt;
    if (::lstat(cut_path.c_str(),&info)==0 || errno!=ENOENT) return std::nullopt;
  }
  const auto mode=wal_exists ? Gro2WalOpenModeV1::RecoverExisting : Gro2WalOpenModeV1::CreateNew;
  auto& wal=reuse ? next_wal.emplace(successor,mode,*reuse) : next_wal.emplace(successor,mode);
  const auto cut=wal.capture_continuation_cut();
  if (!cut || cut->active.byte_cut!=0) return std::nullopt;
  std::optional<Gro2ContinuationCutStoreReceiptV1> receipt;
  const bool cut_exists=::lstat(cut_path.c_str(),&info)==0;
  if (cut_exists) {
    if (!S_ISREG(info.st_mode)) return std::nullopt;
    receipt=Gro2ContinuationCutStoreReceiptV1{cut_path,archive_file_id(info),*cut,receipt_.initial.witnessed_tip};
  } else {
    if (errno!=ENOENT) return std::nullopt;
    receipt=publish_verified_continuation_cut_store(cut_path,wal,*cut,receipt_.initial.witnessed_tip);
  }
  if (!receipt || !can_advance(sealed,*receipt)) return std::nullopt;
  auto& retained=next_store.emplace(*receipt);
  if (cut_exists) {
    // Only a verified staged store can be made durable by this handoff.
    const auto latest=retained.latest();
    if (!latest || !same_cut(*latest,*cut) || !sync_parent(cut_path)) return std::nullopt;
  }
  return Gro2ContinuationManifestSelectionV1{std::move(successor),std::move(*receipt)};
}

bool Gro2ContinuationManifestV1::can_advance(const Gro2SealedContinuationV1& sealed,
    const Gro2ContinuationCutStoreReceiptV1& next) const {
  const auto index=selection_.chain.sealed.size()+1;
  const auto capacity=active_frame_limit(selection_.chain.retirement.snapshot)*kFrameBytes;
  return next.path==gro2_manifest_cut_path_v1(receipt_.path,index) &&
         manifest_successor_matches(selection_.store,sealed,next,capacity);
}

bool Gro2ContinuationManifestV1::advance(const Gro2SealedContinuationV1& sealed,
    const Gro2ContinuationCutStoreReceiptV1& next) {
  if (!healthy()) return false;
  const auto& history=selection_.chain.sealed;
  if (!history.empty() && same_manifest_seal(history.back(),sealed) &&
      same_manifest_store(selection_.store,next)) return true;
  if (!can_advance(sealed,next)) return false;
  Gro2ContinuationCutStoreV1 previous_store(selection_.store);
  const auto verified=recover_gro2_continuation_seal_v1(selection_.chain,previous_store);
  if (!verified || !same_manifest_seal(sealed,*verified)) return false;

  auto updated=selection_;
  updated.chain.sealed.push_back(sealed);
  updated.store=next;
  Gro2ContinuationCutStoreV1 next_store(next);
  Gro2WalV1 next_wal(updated.chain,next.initial);
  return commit_successor(std::move(updated),previous_store,next_store,next_wal);
}

bool Gro2ContinuationManifestV1::commit_successor(
    Gro2ContinuationManifestSelectionV1 updated,const Gro2ContinuationCutStoreV1& previous_store,
    const Gro2ContinuationCutStoreV1& next_store,const Gro2WalV1& next_wal,
    const detail::HistoryVeto* veto) {
  const auto& sealed=updated.chain.sealed.back();
  const auto& next=updated.store;
  // Check both sides of manifest sync. A change during staging must
  // prevent selection. A change during sync must leave the old witness
  // in place even if the new manifest record reached durable storage.
  const auto files_current=[&] {
    if (!manifest_live_cut_matches(next_store,next_wal,next.initial)) return false;
    const auto retained=previous_store.latest();
    return retained && same_cut(*retained,sealed.cut) &&
           (!witness_ || witness_->matches(sealed.cut)) && healthy();
  };
  const auto current=[&] {
    const bool verified=files_current();
    if (!veto || veto->no_changes()) return verified;
    failed_=true;
    if (witness_) witness_->quarantine();
    return false;
  };
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  using Clock=std::chrono::steady_clock;
  const auto measure=gro2_read_metrics_enabled.load(std::memory_order_relaxed);
  const auto start=measure ? Clock::now() : Clock::time_point{};
#endif
  if (!current()) return false;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const auto checked=measure ? Clock::now() : Clock::time_point{};
#endif
  ManifestDigest prior;
  std::copy_n(bytes_.end()-prior.size(),prior.size(),prior.begin());
  const auto encoded=manifest_record(root_binding_,updated.chain.sealed.size(),prior,next,&sealed);
  if (!encoded) return false;
  const auto offset=static_cast<off_t>(bytes_.size());
  bytes_.insert(bytes_.end(),encoded->begin(),encoded->end());
  if (::lseek(descriptor_,0,SEEK_END)!=offset ||
      !runtime::journal_write_exact_v1(descriptor_,encoded->data(),encoded->size())) {
    failed_=true;
    return false;
  }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const auto written=measure ? Clock::now() : Clock::time_point{};
#endif
  if (::fsync(descriptor_)!=0) {
    failed_=true;
    return false;
  }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  const auto synced=measure ? Clock::now() : Clock::time_point{};
#endif
  if (!current()) {
    failed_=true;
    return false;
  }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (measure) {
    const auto end=Clock::now();
    const auto ns=[](Clock::duration d) {
      return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
    };
    gro2_manifest_precheck_ns.fetch_add(ns(checked-start),std::memory_order_relaxed);
    gro2_manifest_encode_write_ns.fetch_add(ns(written-checked),std::memory_order_relaxed);
    gro2_manifest_fsync_ns.fetch_add(ns(synced-written),std::memory_order_relaxed);
    gro2_manifest_postcheck_ns.fetch_add(ns(end-synced),std::memory_order_relaxed);
    gro2_manifest_commits.fetch_add(1,std::memory_order_relaxed);
  }
#endif
  if (witness_) {
    ManifestDigest tip;
    std::copy_n(encoded->begin()+kManifestDigestOffset,tip.size(),tip.begin());
    if (!witness_->rotate(tip,updated.chain.sealed.size(),sealed.cut,next.initial) ||
        !healthy() || !manifest_live_cut_matches(next_store,next_wal,next.initial) ||
        !witness_->matches(next.initial)) {
      failed_=true;
      return false;
    }
  }
  selection_=std::move(updated);
  return true;
}

bool verify_gro2_segment_archive_v1(const Gro2SegmentArchiveV1& expected) {
  return visit_verified_archive(expected,
      [&](std::uint64_t,std::span<const std::uint8_t> bytes) {
        return !expected.packed_bytes || verify_packed_prefix(expected,bytes);
      },
      [] { return true; });
}

std::optional<Gro2SplitSnapshotV1> publish_gro2_split_snapshot_v1(
    const std::filesystem::path& path,const Gro2SegmentArchiveV1& archive,
    const Gro2WalV1& wal) {
  return publish_gro2_split_snapshot_v1(path,archive,wal,0);
}

std::optional<Gro2SplitSnapshotV1> publish_gro2_split_snapshot_v1(
    const std::filesystem::path& path,const Gro2SegmentArchiveV1& archive,
    const Gro2WalV1& wal,std::size_t active_segment_frames) {
  struct stat source_before{},source_after{};
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(path) ||
      !valid_checkpoint_path(wal.path_) ||
      active_segment_frames>kMaxSegmentFrames ||
      archive.packed_bytes || !archive_shape_valid(archive.segment_frames,archive.source.byte_cut) ||
      !wal.matches_prefix_cut(archive.source) ||
      ::fstat(wal.descriptor_,&source_before)!=0) return std::nullopt;

  const std::span<const std::uint8_t> image(wal.journal_bytes_);
  const auto suffix=image.subspan(static_cast<std::size_t>(archive.source.byte_cut));
  if (suffix.size()>archive.segment_frames*kFrameBytes) return std::nullopt;
  const auto exact_source=[&](std::uint64_t offset,std::span<const std::uint8_t> part) {
    return offset<=image.size() && part.size()<=image.size()-offset &&
           std::equal(part.begin(),part.end(),image.begin()+static_cast<std::size_t>(offset));
  };
  if (wal.sync_(wal.descriptor_)!=0 ||
      !visit_verified_archive(archive,exact_source,[] { return true; }))
    return std::nullopt;

  Gro2SplitSnapshotV1 receipt{wal.path_,path,archive,{},suffix.size(),active_segment_frames};
  if (!suffix.empty() &&
      !runtime::plugin_sha256_bytes_v1(suffix,receipt.continuation.sha256))
    return std::nullopt;
  const ScopedDescriptor directory(
      ::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return std::nullopt;
  const auto name=path.filename();
  const auto id=write_archive_file(directory.get(),name.c_str(),suffix);
  if (!id || ::fsync(directory.get())!=0) return std::nullopt;
  receipt.continuation.file=*id;
  const auto recheck_source=[&] { return wal.matches_prefix_cut(archive.source); };
  if (!visit_verified_split(receipt,exact_source,recheck_source) ||
      !wal.path_identity_matches() || ::fstat(wal.descriptor_,&source_after)!=0 ||
      !same_snapshot(source_before,source_after)) return std::nullopt;
  return receipt;
}

std::optional<Gro2WriterRetirementV1> retire_gro2_writer_v1(
    const Gro2SplitSnapshotV1& snapshot,Gro2WalV1& wal) {
  const auto& source_path=snapshot.source_path;
  const auto source=wal.descriptor_;
  struct stat before{},after{};
  if (runtime::HotPathIoScopeV1::active() || snapshot.archive.packed_bytes ||
      wal.continuation_ || source_path!=wal.path_ ||
      !valid_checkpoint_path(source_path) || !wal.healthy() ||
      ::fstat(source,&before)!=0 || !split_matches_locked_source(snapshot,source) ||
      wal.sync_(source)!=0) return std::nullopt;

  const auto image=writer_retirement_image(snapshot);
  if (!image) return std::nullopt;
  Gro2WriterRetirementV1 receipt{snapshot,{}};
  const auto parent=source_path.parent_path();
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return std::nullopt;
  const auto name=retirement_marker(source_path.filename());
  const ScopedDescriptor file(::openat(directory.get(),name.c_str(),
      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600));
  if (file.get()<0) {
    if (errno==EEXIST) wal.status_=Gro2WalStatusV1::Retired;
    return std::nullopt;
  }
  // Presence alone denies legacy admission, including a partial marker.
  wal.status_=Gro2WalStatusV1::Retired;
  struct stat marker{};
  // Persist the empty intent before modifying its contents. If this sync
  // fails, its current presence still denies admission without a receipt.
  if (::fsync(file.get())!=0 || ::fsync(directory.get())!=0 ||
      !runtime::journal_write_exact_v1(file.get(),image->data(),image->size()) ||
      ::fchmod(file.get(),0400)!=0 || ::fsync(file.get())!=0 ||
      ::fstat(file.get(),&marker)!=0) return std::nullopt;
  receipt.marker=archive_file_id(marker);
  if (!split_matches_locked_source(snapshot,source) ||
      !retirement_marker_matches(directory.get(),name,parent,receipt.marker,*image) ||
      !wal.path_identity_matches() || ::fstat(source,&after)!=0 ||
      !same_snapshot(before,after))
    return std::nullopt;
  return receipt;
}

std::optional<Gro2WriterRetirementV1> publish_gro2_packed_genesis_v1(
    const std::filesystem::path& source,std::span<const std::uint8_t> frames,
    const std::array<std::uint8_t,32>& trusted_digest,std::size_t active_frames,
    const std::filesystem::path& witness_path,Gro2QuorumConfigV1 quorum) {
  if (quorum!=Gro2QuorumConfigV1{} &&
      (witness_path.empty() || !detail::Gro2QuorumHeadV1::valid(quorum))) return std::nullopt;
  if ((!witness_path.empty() && !valid_checkpoint_path(witness_path)) ||
      runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(source) ||
      !active_frames || active_frames>kMaxSegmentFrames ||
      frames.empty() || frames.size()>kMaxPackedBytes || frames.size()%kFrameBytes)
    return std::nullopt;
  std::array<std::uint8_t,32> digest;
  if (!runtime::plugin_sha256_bytes_v1(frames,digest) || digest!=trusted_digest)
    return std::nullopt;
  {
    std::map<std::uint64_t,Gro2WalV1::Entry> entries;
    std::vector<std::uint64_t> tokens;
    for (std::size_t at=0;at<frames.size();at+=kFrameBytes) {
      const auto record=decode_gro2(frames.subspan(at,kFrameBytes));
      if (!record || !Gro2WalV1::index_recovered_record(*record,at,entries,tokens))
        return std::nullopt;
    }
    if (!unique_recovered_tokens(tokens)) return std::nullopt;
  }
  const auto packed=detail::pack_history_v1(frames);
  Gro2ArchiveSegmentV1 replica;
  if (!packed || !runtime::plugin_sha256_bytes_v1(*packed,replica.sha256))
    return std::nullopt;
  // A fresh directory is the publication unit. No existing writer, marker,
  // or previous generation may be overlaid, even on a failed attempt.
  const auto parent=source.parent_path();
  if (!valid_checkpoint_path(parent) || ::mkdir(parent.c_str(),0700)!=0 ||
      !sync_parent(parent)) return std::nullopt;
  const ScopedDescriptor dir(::open(parent.c_str(),O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC));
  const auto name=source.filename();
  const auto marker_name=retirement_marker(name);
  const ScopedDescriptor marker(::openat(dir.get(),marker_name.c_str(),
      O_WRONLY|O_NOFOLLOW|O_CREAT|O_EXCL|O_CLOEXEC,0600));
  struct stat marker_info{};
  if (dir.get()<0 || marker.get()<0 || ::fsync(marker.get())!=0 ||
      ::fsync(dir.get())!=0 || ::fstat(marker.get(),&marker_info)!=0)
    return std::nullopt;
  const auto primary=write_archive_file(dir.get(),name.c_str(),*packed);
  const auto tail=write_archive_file(dir.get(),"tail.g2f",{});
  if (!primary || !tail || ::mkdirat(dir.get(),"archive",0700)!=0)
    return std::nullopt;
  const ScopedDescriptor archive_dir(::openat(dir.get(),"archive",
      O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC));
  struct stat archive_info{};
  if (archive_dir.get()<0 || ::fstat(archive_dir.get(),&archive_info)!=0) return std::nullopt;
  const auto copy=write_archive_file(archive_dir.get(),"0.gro2",*packed);
  if (!copy) return std::nullopt;
  replica.file=*copy;
  Gro2SegmentArchiveV1 archive{parent/"archive",archive_file_id(archive_info),{},
      {primary->device,primary->inode,frames.size(),trusted_digest},
      frames.size()/kFrameBytes,{replica},packed->size()};
  const auto catalog=write_archive_file(archive_dir.get(),kArchiveCatalogName,
                                        archive_catalog(archive));
  if (!catalog || ::fsync(archive_dir.get())!=0 || ::fsync(dir.get())!=0)
    return std::nullopt;
  archive.catalog=*catalog;
  Gro2SplitSnapshotV1 snapshot{
      source,parent/"tail.g2f",archive,{*tail,{}},0,active_frames,witness_path,quorum};
  const auto image=writer_retirement_image(snapshot);
  if (!image || !verify_gro2_segment_archive_v1(archive) ||
      !runtime::journal_write_exact_v1(marker.get(),image->data(),image->size()) ||
      ::fchmod(marker.get(),0400)!=0 || ::fsync(marker.get())!=0)
    return std::nullopt;
  auto published=recover_gro2_writer_retirement_v1(snapshot);
  if (!published || !archive_file_id_matches(marker_info,published->marker)) return std::nullopt;
  return published;
}

std::optional<Gro2WriterRetirementV1> recover_gro2_writer_retirement_v1(
    const Gro2SplitSnapshotV1& snapshot) {
  const auto& source_path=snapshot.source_path;
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(source_path))
    return std::nullopt;
  const ScopedDescriptor source(open_locked_retirement_source(source_path));
  struct stat before{},after{},marker{};
  if (source.get()<0 || ::fstat(source.get(),&before)!=0) return std::nullopt;

  const auto image=writer_retirement_image(snapshot);
  if (!image) return std::nullopt;
  const auto parent=source_path.parent_path();
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return std::nullopt;
  const auto name=retirement_marker(source_path.filename());
  const ScopedDescriptor file(::openat(directory.get(),name.c_str(),
      O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK));
  if (file.get()<0 || ::fstat(file.get(),&marker)!=0 ||
      !S_ISREG(marker.st_mode)) return std::nullopt;
  const auto id=archive_file_id(marker);
  if (!retirement_marker_matches(directory.get(),name,parent,id,*image) ||
      !split_matches_locked_source(snapshot,source.get()) ||
      ::fsync(source.get())!=0 || ::fsync(file.get())!=0 || ::fsync(directory.get())!=0 ||
      !retirement_marker_matches(directory.get(),name,parent,id,*image) ||
      !same_file(source.get(),source_path) || ::fstat(source.get(),&after)!=0 ||
      !same_snapshot(before,after)) return std::nullopt;
  return Gro2WriterRetirementV1{snapshot,id};
}

Gro2SplitWriterLeaseV1::Gro2SplitWriterLeaseV1(
    std::filesystem::path source_path,int descriptor)
    :source_path_(std::move(source_path)),descriptor_(descriptor),owner_pid_(::getpid()) {}

Gro2SplitWriterLeaseV1::~Gro2SplitWriterLeaseV1() {
  if (descriptor_>=0) ::close(descriptor_);
}

Gro2SplitWriterLeaseV1::Gro2SplitWriterLeaseV1(Gro2SplitWriterLeaseV1&& other) noexcept
    :source_path_(std::move(other.source_path_)),
     descriptor_(std::exchange(other.descriptor_,-1)),owner_pid_(other.owner_pid_) {}

bool Gro2SplitWriterLeaseV1::owns_writer_lock() const noexcept {
  return owner_pid_==::getpid() && same_file(descriptor_,source_path_);
}

std::optional<Gro2SplitWriterLeaseV1> acquire_gro2_split_writer_v1(
    const Gro2WriterRetirementV1& receipt) {
  return Gro2SplitWriterLeaseV1::acquire(receipt,{});
}

std::optional<Gro2SplitWriterLeaseV1> Gro2SplitWriterLeaseV1::acquire(
    const Gro2WriterRetirementV1& receipt,std::span<const std::uint8_t> prefix,bool rehash) {
  const auto& source_path=receipt.snapshot.source_path;
  const auto& archive=receipt.snapshot.archive;
  if (rehash && (prefix.empty() || !archive.packed_bytes || archive.segments.size()!=1 ||
                 prefix.size()!=physical_prefix_size(archive) || receipt.snapshot.continuation_bytes))
    return std::nullopt;
  if (runtime::HotPathIoScopeV1::active() || !valid_checkpoint_path(source_path))
    return std::nullopt;
  ScopedDescriptor source(open_locked_retirement_source(source_path));
  struct stat before{},after{};
  if (source.get()<0 || ::fstat(source.get(),&before)!=0) return std::nullopt;

  const auto image=writer_retirement_image(receipt.snapshot);
  if (!image) return std::nullopt;
  const auto parent=source_path.parent_path();
  const ScopedDescriptor directory(
      ::open(parent.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC));
  if (directory.get()<0) return std::nullopt;
  const auto name=retirement_marker(source_path.filename());
  if (!retirement_marker_matches(directory.get(),name,parent,receipt.marker,*image) ||
      !split_matches_locked_source(receipt.snapshot,source.get(),[] { return true; },
          [&](std::uint64_t offset,std::span<const std::uint8_t> part) {
            // A zero-length continuation is still checked by visit_verified_split.
            return !rehash || (offset==prefix.size() ? part.empty() :
                offset==0 && part.size()==prefix.size() &&
                archive_digest_matches(archive.segments.front(),part));
          },nullptr,prefix) ||
      !retirement_marker_matches(directory.get(),name,parent,receipt.marker,*image) ||
      !same_file(source.get(),source_path) || ::fstat(source.get(),&after)!=0 ||
      !same_snapshot(before,after)) return std::nullopt;
  Gro2SplitWriterLeaseV1 lease(source_path,source.get());
  (void)source.release();
  return lease;
}

bool Gro2WalV1::index_recovered_record(const Gro2RecordV1& record,
    std::uint64_t offset,std::map<std::uint64_t,Entry>& entries,
    std::vector<std::uint64_t>& ready_risk_tokens) {
  const auto plan_id=record.fields[0];
  if (record.kind==Gro2KindV1::Ready) {
    if (entries.contains(plan_id)) return false;
    entries.emplace(plan_id,Entry{record.version,offset,{}});
    ready_risk_tokens.push_back(record.fields[kReadyRiskTokenField]);
  } else {
    const auto found=entries.find(plan_id);
    if (found==entries.end() || found->second.unknown_offset ||
        found->second.ready_version!=record.version) return false;
    found->second.unknown_offset=offset;
  }
  return true;
}

std::optional<Gro2UnknownEvidenceV1> recover_gro2_split_unknown_v1(
    const Gro2SplitSnapshotV1& snapshot,std::uint64_t plan_id) {
  if (snapshot.quorum!=Gro2QuorumConfigV1{}) return std::nullopt;
  std::map<std::uint64_t,Gro2WalV1::Entry> entries;
  std::vector<std::uint64_t> tokens;
  std::optional<Gro2RecordV1> ready,unknown;
  const auto replay=[&](std::uint64_t offset,std::span<const std::uint8_t> bytes) {
    for (std::size_t at=0;at<bytes.size();at+=kFrameBytes) {
      const auto record=decode_gro2(bytes.subspan(at,kFrameBytes));
      if (!record || !Gro2WalV1::index_recovered_record(*record,offset+at,entries,tokens))
        return false;
      if (record->fields[0]==plan_id) {
        if (record->kind==Gro2KindV1::Ready) ready=*record;
        else unknown=*record;
      }
    }
    return true;
  };
  const auto replay_split=[&](std::uint64_t offset,std::span<const std::uint8_t> bytes) {
    if (!snapshot.archive.packed_bytes || offset) return replay(offset,bytes);
    return replay_packed_prefix(snapshot.archive,bytes,replay);
  };
  if (!visit_verified_split(snapshot,replay_split,[] { return true; }) ||
      !unique_recovered_tokens(tokens) ||
      !ready || !unknown) return std::nullopt;
  const auto& entry=entries.at(plan_id);
  const auto& source=snapshot.archive.source;
  return Gro2UnknownEvidenceV1{snapshot.source_path,source.device,source.inode,
      entry.ready_offset,*entry.unknown_offset,*ready,*unknown};
}

// Replay receives verified logical frames only on cold recovery. A private
// live handoff still reads all physical files and checks both copies.
template<class Replay>
bool Gro2WalV1::ActiveContinuation::LocalHistory::restore(
    int source,std::uint64_t base,std::size_t generation,HistoryImages* prior,const Replay& replay) {
  const auto& archive=retirement.snapshot.archive;
  const auto prefix_size=physical_prefix_size(archive);
  std::vector<std::uint8_t> reference;
  const auto max_reference=kMaxPackedBytes;
  if (prior) reference=std::move(prior->prefix);
  const bool inherited=!reference.empty();
  if (!inherited && prefix_size<=max_reference) reference.reserve(prefix_size);
  const auto sealed_base=archive.source.byte_cut+retirement.snapshot.continuation_bytes;
  const auto sealed_bytes=base-sealed_base;
  // Spend the remaining image budget on whole generations in replay order.
  // A new seal must not evict all earlier verified images. The physical
  // prefix size can differ from the logical offset of the first seal.
  const auto available=max_reference-std::min(max_reference,reference.capacity());
  auto keep_bytes=std::min(sealed.size(),available/generation)*generation;
  std::vector<std::uint8_t> seals;
  // Once the budget is saturated, retain the existing allocation. On
  // growth, drop it before reserving a larger one if both would not fit.
  if (prior && prior->seals.size()==keep_bytes) seals=std::move(prior->seals);
  if (prior && prior->seals.capacity()>available-keep_bytes)
    std::vector<std::uint8_t>{}.swap(prior->seals);
  seals.reserve(keep_bytes);
  if (seals.capacity()>available) {
    std::vector<std::uint8_t>{}.swap(seals);
    keep_bytes=0;
  }
  const std::span<const std::uint8_t> prior_seals=
      prior && seals.empty() ? std::span(prior->seals) : std::span(seals);
  const auto replay_seal=[&](std::uint64_t offset,std::span<const std::uint8_t> bytes) {
    if (seals.size()<keep_bytes) {
      if (offset!=sealed_base+seals.size() || bytes.size()!=generation) return false;
      seals.insert(seals.end(),bytes.begin(),bytes.end());
    }
    return prior || replay(offset,bytes);
  };
  const auto replay_split=[&](std::uint64_t offset,std::span<const std::uint8_t> bytes) {
    if (!inherited && prefix_size<=max_reference && offset<prefix_size) {
      if (reference.size()!=offset || bytes.size()>prefix_size-offset) return false;
      reference.insert(reference.end(),bytes.begin(),bytes.end());
    }
    if (prior) return true;
    if (!archive.packed_bytes || offset) return replay(offset,bytes);
    // Until the complete replay succeeds this constructor cannot publish
    // an index. A malformed tail or logical digest failure rejects the WAL.
    return replay_packed_prefix(archive,bytes,replay);
  };
  const auto prior_prefix=inherited ? std::span(reference) : std::span<std::uint8_t>{};
  // A live restore has a locked source. Compare it in the same pass as
  // the replica, even though the lease acquisition already checked it.
  const bool paired=history_reader && inherited && archive.packed_bytes &&
                    !retirement.snapshot.continuation_bytes;
  const auto accept=[] { return true; };
  const bool verified=paired ?
      split_matches_locked_source(retirement.snapshot,source,accept,replay_split,nullptr,prior_prefix) :
      visit_verified_split(retirement.snapshot,replay_split,accept,nullptr,prior_prefix);
  if (!verified ||
      !visit_verified_sealed(retirement.snapshot,sealed,replay_seal,
                             nullptr,prior_seals) ||
      seals.size()!=keep_bytes) return false;
  if (reference.size()==prefix_size && reference.capacity()<=max_reference)
    images.prefix=std::move(reference);
  images.seals=std::move(seals);
  const auto largest=std::max<std::uint64_t>(
      images.prefix.empty() ?
          std::min<std::uint64_t>(prefix_size,archive.segment_frames*kFrameBytes) : 0,
      images.seals.size()==sealed_bytes ? 0 : generation);
  if (largest<=8U*1024U*1024U) scratch.resize(largest);
  return true;
}

void Gro2WalV1::recover(const Gro2ContinuationCutV1* cutoff,RotationIndex* index) {
  struct stat info{},after{};
  if (!path_identity_matches() || ::fstat(descriptor_,&info)!=0 ||
      info.st_size<0) return;
  const auto size=static_cast<std::uint64_t>(info.st_size);
  if (index && (size || cutoff || !continuation_ ||
                !continuation_->history.retirement.snapshot.archive.packed_bytes ||
                continuation_->history.sealed.empty() ||
                !same_manifest_seal(index->seal,continuation_->history.sealed.back().receipt))) {
    status_=Gro2WalStatusV1::Corrupt;
    return;
  }
  if (size%kFrameBytes) {
    status_=Gro2WalStatusV1::UncertainTail;
    return;
  }
  const auto replay=[&](std::uint64_t offset,std::span<const std::uint8_t> bytes) {
    for (std::size_t at=0;at<bytes.size();at+=kFrameBytes) {
      const auto record=decode_gro2(bytes.subspan(at,kFrameBytes));
      if (!record || !index_recovered_record(*record,offset+at,entries_,ready_risk_tokens_))
        return false;
      if (record->kind==Gro2KindV1::Ready) ready_versions_.set(record->version);
    }
    return true;
  };
  if (continuation_) {
    if (size>continuation_->capacity_bytes) {
      status_=Gro2WalStatusV1::Corrupt;
      return;
    }
    if (!continuation_->history.restore(continuation_->lease.descriptor_,
                                        continuation_->base,continuation_->capacity_bytes,
                                        index ? &index->images : nullptr,replay)) {
      status_=Gro2WalStatusV1::Corrupt;
      return;
    }
  }
  std::array<std::uint8_t,kVerificationBlockBytes> block;
  for (std::uint64_t at=0;at<size;) {
    const auto length=static_cast<std::size_t>(std::min<std::uint64_t>(block.size(),size-at));
    const auto bytes=std::span(block).first(length);
    const auto transferred=read_prefix_at(descriptor_,at,bytes,&read_stats_);
    // A complete malformed frame precedes an I/O error in later bytes.
    if (!replay(logical_base()+at,bytes.first(transferred-transferred%kFrameBytes))) {
      status_=Gro2WalStatusV1::Corrupt;
      return;
    }
    if (transferred!=length) return;
    journal_bytes_.insert(journal_bytes_.end(),bytes.begin(),bytes.end());
    at+=length;
  }
  // Both physical copies and every sealed generation just passed fresh
  // verification against the same commitments as the predecessor. Only the
  // CPU work of decoding, sorting and rebuilding the indexes is elided.
  if (index) {
    entries_=std::move(index->entries);
    ready_versions_=index->versions;
    ready_risk_tokens_=std::move(index->frozen);
    appended_risk_tokens_=std::move(index->appended);
  } else if (!unique_recovered_tokens(ready_risk_tokens_)) {
    status_=Gro2WalStatusV1::Corrupt;
    return;
  }
  if (!path_identity_matches() || ::fstat(descriptor_,&after)!=0 ||
      info.st_size!=after.st_size || !same_times(info,after) ||
      ::lseek(descriptor_,0,SEEK_END)<0)
    return;
  if (cutoff && !matches_continuation_cut(*cutoff,archive_file_id(after))) {
    status_=Gro2WalStatusV1::Corrupt;
    return;
  }
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
  if (continuation_ && !continuation_->active_sha.append(journal_bytes_)) return;
#endif
  if (continuation_ && (::fsync(descriptor_)!=0 || !bytes_match())) return;
  status_=Gro2WalStatusV1::Ready;
}
void Gro2WalV1::fail_append() noexcept {
  if (witness_) witness_->revoke();
  status_=Gro2WalStatusV1::IoError;
}

bool Gro2WalV1::append_verified_frame(const Gro2FrameV1& frame) {
  const auto offset=::lseek(descriptor_,0,SEEK_END);
  if (offset<0 || static_cast<std::uint64_t>(offset)!=journal_bytes_.size()) {
    fail_append();
    return false;
  }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  struct stat before{};
  const bool measured=gro2_write_metrics_enabled.load(std::memory_order_relaxed);
  const bool have_before=measured && ::fstat(descriptor_,&before)==0 &&
                         before.st_size>=0 && before.st_size==offset;
#endif
  if (witness_ && !witness_->prepare(detail::Gro2QuorumHeadV1::Change::Append,frame,journal_bytes_)) {
    fail_append();
    return false;
  }
  Gro2CommitContextV1 commit_context{&write_,&sync_};
  const runtime::JournalCommitIoV1 commit_io{
      &commit_context,gro2_commit_write_v1,gro2_commit_sync_v1};
  if (runtime::journal_commit_bytes_v1(descriptor_,frame,commit_io)!=
      runtime::JournalCommitStatusV1::Durable) {
    fail_append();
    return false;
  }
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  if (measured) {
    gro2_durable_syncs.fetch_add(1,std::memory_order_relaxed);
    struct stat after{};
    if (have_before && ::fstat(descriptor_,&after)==0 &&
        after.st_size>=before.st_size) {
      gro2_file_growth_bytes.fetch_add(
          static_cast<std::uint64_t>(after.st_size-before.st_size),
          std::memory_order_relaxed);
    } else {
      gro2_write_measurement_errors.fetch_add(1,std::memory_order_relaxed);
    }
  }
#endif
  if (!bytes_match(&frame)) {
    fail_append();
    return false;
  }
#ifdef GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1
  if (continuation_ && (continuation_->active_sha.size()!=journal_bytes_.size() ||
                        !continuation_->active_sha.append(frame))) {
    fail_append();
    return false;
  }
#endif
  return true;
}
Gro2ReadyStatusV1 Gro2WalV1::append_ready(const Gro2RecordV1& input) {
  return append_ready_impl(input,nullptr);
}
Gro2ReadyStatusV1 Gro2WalV1::append_ready_impl(
    const Gro2RecordV1& input,ActiveAppend* closing) {
  const auto record=input; // Bind the index to the encoded value across I/O callbacks.
  using Status=Gro2ReadyStatusV1;
  if (continuation_ && !continuation_->history.retirement.snapshot.witness_path.empty() &&
      (!witness_ || !witness_->append_entry(active_read_selected()))) {
    verification_failed_=true;
    return Status::Unavailable;
  }
  if (owner_pid_!=::getpid() || status_!=Gro2WalStatusV1::Ready) return Status::Unavailable;
  const auto frame=record.kind==Gro2KindV1::Ready ? encode_gro2(record) : std::nullopt;
  const auto plan_id=record.fields[0];
  const auto risk_token=record.fields[kReadyRiskTokenField];
  if (!frame) return healthy() ? Status::Conflict : Status::Unavailable;
  Gro2RecordV1 prior;
  switch (read_plan_status(plan_id,&prior)) {
    case Gro2PlanStatusV1::Unavailable: return Status::Unavailable;
    case Gro2PlanStatusV1::Unknown: return Status::AlreadyUnknown;
    case Gro2PlanStatusV1::Ready:
      return prior.version==record.version && prior.fields==record.fields ?
          Status::Replay : Status::Conflict;
    case Gro2PlanStatusV1::Missing: break;
  }
  if (appended_risk_tokens_.contains(risk_token) ||
      std::binary_search(ready_risk_tokens_.begin(),ready_risk_tokens_.end(),risk_token))
    return Status::Conflict;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  count_lookup(gro2_token_misses);
#endif
  if (segment_full()) return Status::SegmentFull;
  if (!append_verified_frame(*frame)) return Status::IoError;
  try {
    if (!appended_risk_tokens_.insert(risk_token).second) {
      fail_append();
      return Status::IoError;
    }
    entries_.emplace(plan_id,Entry{record.version,logical_base()+journal_bytes_.size(),{}});
    ready_versions_.set(record.version);
    journal_bytes_.insert(journal_bytes_.end(),frame->begin(),frame->end());
  } catch (...) {
    fail_append();
    return Gro2ReadyStatusV1::IoError;
  }
  if (retain_cut_ && !retain_current_cut(closing)) return Status::IoError;
  return Gro2ReadyStatusV1::Appended;
}
Gro2UnknownStatusV1 Gro2WalV1::append_unknown(std::uint64_t plan_id) {
  return append_unknown_impl(plan_id,nullptr);
}
Gro2UnknownStatusV1 Gro2WalV1::append_unknown_if_ready(const Gro2RecordV1& expected) {
  const auto ready=expected;
  return append_unknown_impl(ready.fields[0],&ready);
}
Gro2UnknownStatusV1 Gro2WalV1::append_unknown_impl(
    std::uint64_t plan_id,const Gro2RecordV1* expected,ActiveAppend* closing) {
  using Status=Gro2UnknownStatusV1;
  if (continuation_ && !continuation_->history.retirement.snapshot.witness_path.empty() &&
      (!witness_ || !witness_->append_entry(active_read_selected()))) {
    verification_failed_=true;
    return Status::Unavailable;
  }
  if (owner_pid_!=::getpid() || status_!=Gro2WalStatusV1::Ready) return Status::Unavailable;
  Gro2RecordV1 ready;
  switch (read_plan_status(plan_id,&ready)) {
    case Gro2PlanStatusV1::Unavailable: return Status::Unavailable;
    case Gro2PlanStatusV1::Missing: return Status::Missing;
    case Gro2PlanStatusV1::Unknown: return Status::AlreadyUnknown;
    case Gro2PlanStatusV1::Ready: break;
  }
  if (expected && (expected->kind!=Gro2KindV1::Ready ||
                   expected->version!=ready.version ||
                   expected->fields!=ready.fields)) return Status::Unavailable;
  Gro2RecordV1 record;
  record.kind=Gro2KindV1::Unknown;
  record.version=ready.version;
  record.fields[0]=plan_id;
  const auto frame=encode_gro2(record);
  if (segment_full()) return Status::SegmentFull;
  if (!frame || !append_verified_frame(*frame)) {
    fail_append();
    return Gro2UnknownStatusV1::IoError;
  }
  try {
    const auto offset=logical_base()+journal_bytes_.size();
    journal_bytes_.insert(journal_bytes_.end(),frame->begin(),frame->end());
    entries_.at(plan_id).unknown_offset=offset;
  } catch (...) {
    fail_append();
    return Gro2UnknownStatusV1::IoError;
  }
  if (retain_cut_ && !retain_current_cut(closing)) return Status::IoError;
  // Without a retention callback the final byte check preceded index
  // publication. Recheck after insertion before attesting the new state.
  if (expected && !retain_cut_ && !healthy()) return Status::Unavailable;
  return Gro2UnknownStatusV1::Appended;
}
bool Gro2WalV1::observation_allowed() const noexcept {
  // Raw cold verification and genesis construction confer no route evidence.
  // For an active-only lookup the worker has just validated this writer
  // and generation. Index lookup does no I/O. All successful and missing
  // paths still read the entire cut before and after comparing the active
  // WAL. The worker checks custody again after the final witness read.
  return !continuation_ || !continuation_->history.retirement.snapshot.quorum.cluster_id ||
         (witness_ && (active_read_selected() || witness_->retained()));
}

Gro2PlanStatusV1 Gro2WalV1::plan_status(std::uint64_t plan_id) const {
  if (!observation_allowed()) return Gro2PlanStatusV1::Unavailable;
  return read_plan_status(plan_id,nullptr);
}

Gro2PlanStatusV1 Gro2WalV1::read_plan(std::uint64_t plan_id,Gro2RecordV1& ready) const {
  if (!observation_allowed()) return Gro2PlanStatusV1::Unavailable;
  return read_plan_status(plan_id,&ready);
}

// Capture an archived frame during full verification. The active image is
// already held for comparison and may be decoded only after it matches.
std::optional<Gro2RecordV1> Gro2WalV1::verified_frame_at(std::uint64_t offset) const {
  if (status_!=Gro2WalStatusV1::Ready || offset%kFrameBytes) return std::nullopt;
  if (offset<logical_base()) {
    HistoricalFrameCapture historical{offset};
    if (!bytes_match(nullptr,false,&historical) || !historical.found) return std::nullopt;
    return decode_gro2(historical.frame);
  }
  const auto at=offset-logical_base();
  if (!healthy() || at>journal_bytes_.size() || journal_bytes_.size()-at<kFrameBytes)
    return std::nullopt;
  return decode_gro2(std::span(journal_bytes_).subspan(at,kFrameBytes));
}

Gro2PlanStatusV1 Gro2WalV1::read_plan_status(std::uint64_t plan_id,Gro2RecordV1* ready) const {
  using Status=Gro2PlanStatusV1;
  // Public reads check observation authority. Appends have already checked
  // the stricter writer binding. Reject a fork or hot path before index access.
  if (owner_pid_!=::getpid() || status_!=Gro2WalStatusV1::Ready ||
      (continuation_ && runtime::HotPathIoScopeV1::active())) return Status::Unavailable;
  const auto found=entries_.find(plan_id);
  if (found==entries_.end()) {
    if (!healthy()) return Status::Unavailable;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    count_lookup(gro2_plan_misses);
#endif
    return Status::Missing;
  }
  const auto& entry=found->second;
  if (ready) {
    const auto record=verified_frame_at(entry.ready_offset);
    if (!record || record->kind!=Gro2KindV1::Ready || record->fields[0]!=plan_id ||
        record->version!=entry.ready_version) return Status::Unavailable;
    *ready=*record;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    count_lookup(entry.ready_offset<logical_base() ? gro2_historical_ready_reads :
                                                    gro2_active_ready_reads);
#endif
  } else if (!healthy()) return Status::Unavailable;
  return entry.unknown_offset ? Status::Unknown : Status::Ready;
}
std::optional<bool> Gro2WalV1::unknown(std::uint64_t plan_id) const {
  const auto status=plan_status(plan_id);
  if (status==Gro2PlanStatusV1::Ready || status==Gro2PlanStatusV1::Unknown)
    return status==Gro2PlanStatusV1::Unknown;
  return std::nullopt;
}

std::optional<Gro2UnknownEvidenceV1> Gro2WalV1::capture_unknown(
    std::uint64_t plan_id) const {
  Gro2RecordV1 ready;
  if (read_plan(plan_id,ready)!=Gro2PlanStatusV1::Unknown) return std::nullopt;
  const auto& entry=entries_.at(plan_id);
  const auto ready_offset=entry.ready_offset;
  const auto unknown_offset=*entry.unknown_offset;
  if (sync_(descriptor_)!=0) return std::nullopt;
  const auto unknown=verified_frame_at(unknown_offset);
  if (!unknown || unknown->kind!=Gro2KindV1::Unknown ||
      unknown->version!=ready.version || unknown->fields[0]!=plan_id) return std::nullopt;
  if (continuation_) {
    const auto& snapshot=continuation_->history.retirement.snapshot;
    const auto& source=snapshot.archive.source;
    return Gro2UnknownEvidenceV1{snapshot.source_path,source.device,source.inode,
        ready_offset,unknown_offset,ready,*unknown};
  }
  struct stat info{};
  if (::fstat(descriptor_,&info)!=0) return std::nullopt;
  return Gro2UnknownEvidenceV1{path_,static_cast<std::uint64_t>(info.st_dev),
      static_cast<std::uint64_t>(info.st_ino),
      ready_offset,unknown_offset,ready,*unknown};
}

std::optional<Gro2RecordV1> Gro2WalV1::ready(
    std::uint64_t plan_id) const {
  Gro2RecordV1 record;
  const auto status=read_plan(plan_id,record);
  if (status==Gro2PlanStatusV1::Ready || status==Gro2PlanStatusV1::Unknown)
    return record;
  return std::nullopt;
}

std::optional<bool> Gro2WalV1::has_ready_version(
    std::uint16_t version) const {
  if (!observation_allowed() || !healthy()) return std::nullopt;
  return version<ready_versions_.size() && ready_versions_.test(version);
}

} // namespace gtrader::ems

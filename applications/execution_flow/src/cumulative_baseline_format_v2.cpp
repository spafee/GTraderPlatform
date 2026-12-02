#include <gtrader/execution_flow/cumulative_baseline_format_v2.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <limits>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace gtrader::execution_flow {
namespace {
using Bytes=std::vector<std::uint8_t>;
using Cut=MaterializedCutV1;
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kMaxFrame=2*1024*1024;
constexpr std::size_t kSealSize=16;

bool valid_path(const std::filesystem::path& path) {
  return !path.empty() && path.is_absolute() &&
      path.lexically_normal()==path && path.native().size()<=4096 &&
      path.native().find('\0')==std::string::npos;
}
void put(Bytes& bytes,std::uint64_t value,int width) {
  for (int shift=(width-1)*8;shift>=0;shift-=8)
    bytes.push_back(static_cast<std::uint8_t>(value>>shift));
}
std::uint32_t crc32(const std::uint8_t* data,std::size_t size) {
  std::uint32_t running=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    running^=data[i];
    for (int bit=0;bit<8;++bit)
      running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
  }
  return ~running;
}
bool stable(const struct stat& a,const struct stat& b) {
  return a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
      a.st_size==b.st_size &&
#ifdef __APPLE__
      a.st_mtimespec.tv_sec==b.st_mtimespec.tv_sec &&
      a.st_mtimespec.tv_nsec==b.st_mtimespec.tv_nsec &&
      a.st_ctimespec.tv_sec==b.st_ctimespec.tv_sec &&
      a.st_ctimespec.tv_nsec==b.st_ctimespec.tv_nsec;
#else
      a.st_mtim.tv_sec==b.st_mtim.tv_sec &&
      a.st_mtim.tv_nsec==b.st_mtim.tv_nsec &&
      a.st_ctim.tv_sec==b.st_ctim.tv_sec &&
      a.st_ctim.tv_nsec==b.st_ctim.tv_nsec;
#endif
}
bool named(int fd,const std::filesystem::path& path,struct stat& info) {
  struct stat at_path{};
  return ::fstat(fd,&info)==0 && S_ISREG(info.st_mode) &&
      ::lstat(path.c_str(),&at_path)==0 && S_ISREG(at_path.st_mode) &&
      info.st_dev==at_path.st_dev && info.st_ino==at_path.st_ino;
}
bool read_all(int fd,Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::pread(fd,bytes.data()+at,bytes.size()-at,
                         static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool write_all(int fd,const Bytes& bytes) {
  std::size_t at{};
  while (at<bytes.size()) {
    const auto n=::write(fd,bytes.data()+at,bytes.size()-at);
    if (n<0 && errno==EINTR) continue;
    if (n<=0) return false;
    at+=static_cast<std::size_t>(n);
  }
  return true;
}
bool sync_parent(const std::filesystem::path& path) {
  const int fd=::open(path.parent_path().c_str(),
                      O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
}
bool post_seal_passes(const std::function<bool()>& check) noexcept {
  if (!check) return true;
  try { return check(); }
  catch (...) { return false; }
}
std::optional<Cut> exact_cut(const std::filesystem::path& path) {
  if (!valid_path(path)) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  bool okay=named(fd,path,before) && before.st_size>=0 &&
      before.st_size<=static_cast<off_t>(kMaxFrame);
  Bytes bytes;
  if (okay) {
    bytes.resize(static_cast<std::size_t>(before.st_size));
    okay=read_all(fd,bytes) && named(fd,path,after) && stable(before,after);
  }
  ::close(fd);
  if (!okay) return std::nullopt;
  return Cut{static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),bytes.size(),
      crc32(bytes.data(),bytes.size())};
}
bool put_path(Bytes& bytes,const std::filesystem::path& path) {
  if (!valid_path(path)) return false;
  const auto& name=path.native();
  put(bytes,name.size(),2);
  bytes.insert(bytes.end(),name.begin(),name.end());
  return true;
}
void put_cut(Bytes& bytes,const Cut& cut) {
  for (const auto value:cut) put(bytes,value,8);
}
bool put_bound(Bytes& bytes,const MaterializedBoundFileV1& file) {
  if (!put_path(bytes,file.path)) return false;
  put_cut(bytes,file.cut);
  return true;
}
struct Reader {
  const Bytes& bytes;
  std::size_t at{},end{};
  bool okay{true};
  std::uint64_t integer(std::size_t width) {
    if (!okay || width>8 || at>end || width>end-at) {
      okay=false;return 0;
    }
    std::uint64_t result{};
    for (std::size_t i=0;i<width;++i) result=(result<<8U)|bytes[at++];
    return result;
  }
  std::filesystem::path path() {
    const auto size=integer(2);
    if (!okay || !size || size>4096 || size>end-at) {
      okay=false;return {};
    }
    const std::string name(bytes.begin()+static_cast<std::ptrdiff_t>(at),
        bytes.begin()+static_cast<std::ptrdiff_t>(at+size));
    at+=static_cast<std::size_t>(size);
    const std::filesystem::path result(name);
    if (!valid_path(result)) okay=false;
    return result;
  }
  Cut cut() {
    Cut result{};
    for (auto& value:result) value=integer(8);
    return result;
  }
  MaterializedBoundFileV1 bound() { return {path(),cut()}; }
};
bool valid_bound(const MaterializedBoundFileV1& file) {
  return valid_path(file.path) && file.cut[0] && file.cut[1] &&
      file.cut[2]<=static_cast<std::uint64_t>(LLONG_MAX) &&
      file.cut[3]<=UINT32_MAX;
}
auto stream_key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}
bool same_source(const ActiveSourcePrefixCutV1& a,
                 const ActiveSourcePrefixCutV1& b) {
  return stream_key(a.stream)==stream_key(b.stream) &&
      a.path==b.path && a.device==b.device && a.inode==b.inode &&
      a.byte_size==b.byte_size && a.crc32==b.crc32 &&
      a.classified_sequence==b.classified_sequence;
}
bool same_role(const RetiredRoleFrameV1& a,const RetiredRoleFrameV1& b) {
  return stream_key(a.retired_stream)==stream_key(b.retired_stream) &&
      a.terminal_sequence==b.terminal_sequence &&
      a.source_index==b.source_index && a.path==b.path &&
      a.device==b.device && a.inode==b.inode;
}
bool metadata_matches(const HistoricalArchiveSourceV1& source) {
  const auto& cut=source.prefix;
  struct stat first{},last{};
  if (!valid_path(cut.path) ||
      ::lstat(cut.path.c_str(),&first)!=0 ||
      !S_ISREG(first.st_mode) || first.st_size<0 ||
      static_cast<std::uint64_t>(first.st_dev)!=cut.device ||
      static_cast<std::uint64_t>(first.st_ino)!=cut.inode ||
      static_cast<std::uint64_t>(first.st_size)!=cut.byte_size ||
      ::lstat(cut.path.c_str(),&last)!=0 || !stable(first,last))
    return false;
#ifdef __APPLE__
  return source.wal_times==std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(first.st_mtimespec.tv_sec),
      static_cast<std::uint64_t>(first.st_mtimespec.tv_nsec),
      static_cast<std::uint64_t>(first.st_ctimespec.tv_sec),
      static_cast<std::uint64_t>(first.st_ctimespec.tv_nsec)};
#else
  return source.wal_times==std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(first.st_mtim.tv_sec),
      static_cast<std::uint64_t>(first.st_mtim.tv_nsec),
      static_cast<std::uint64_t>(first.st_ctim.tv_sec),
      static_cast<std::uint64_t>(first.st_ctim.tv_nsec)};
#endif
}
struct Frame {
  Cut self{};
  std::uint16_t version{2};
  std::uint8_t operation{1};
  MaterializedBoundFileV1 predecessor_archive,predecessor_baseline;
  std::optional<MaterializedBoundFileV1> predecessor_cumulative;
  MaterializedBoundFileV1 latest_archive,latest_baseline;
  MaterializedBoundFileV1 registry,manifest;
  std::vector<RetiredRoleFrameV1> roles;
};
std::optional<Frame> read_frame(const MaterializedBoundFileV1& file) {
  if (!valid_bound(file) || file.cut[2]<64 ||
      file.cut[2]>kMaxFrame) return std::nullopt;
  const int fd=::open(file.path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  bool okay=named(fd,file.path,before) && before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_size)==file.cut[2];
  Bytes bytes;
  if (okay) {
    bytes.resize(static_cast<std::size_t>(before.st_size));
    okay=read_all(fd,bytes) && named(fd,file.path,after) &&
        stable(before,after);
  }
  ::close(fd);
  if (!okay || Cut{static_cast<std::uint64_t>(before.st_dev),
                   static_cast<std::uint64_t>(before.st_ino),bytes.size(),
                   crc32(bytes.data(),bytes.size())}!=file.cut ||
      bytes[0]!='G' || bytes[1]!='H' || bytes[2]!='B' || bytes[3]!='2')
    return std::nullopt;
  Reader header{bytes,4,bytes.size()};
  const auto frame_size=header.integer(4),version=header.integer(2);
  if (!header.okay || (version!=2 && version!=3) || frame_size<18 ||
      frame_size+kSealSize!=bytes.size()) return std::nullopt;
  Reader trailer{bytes,static_cast<std::size_t>(frame_size-8),
                 static_cast<std::size_t>(frame_size)};
  const auto checksum=trailer.integer(4),marker=trailer.integer(4);
  Reader seal{bytes,static_cast<std::size_t>(frame_size),bytes.size()};
  if (checksum!=crc32(bytes.data(),frame_size-8) ||
      marker!=kMarker || seal.integer(1)!='G' ||
      seal.integer(1)!='H' || seal.integer(1)!='B' ||
      seal.integer(1)!='S' || seal.integer(4)!=checksum ||
      seal.integer(4)!=frame_size || seal.integer(4)!=kMarker ||
      !seal.okay || seal.at!=seal.end) return std::nullopt;
  Reader r{bytes,10,static_cast<std::size_t>(frame_size-8)};
  const auto operation=r.integer(1);
  Frame result;
  result.self=file.cut;
  result.version=static_cast<std::uint16_t>(version);
  result.operation=static_cast<std::uint8_t>(operation);
  const auto predecessor_kind=version==3 ? r.integer(1) : 1;
  result.predecessor_archive=r.bound();
  result.predecessor_baseline=r.bound();
  if (predecessor_kind==2) result.predecessor_cumulative=r.bound();
  result.latest_archive=r.bound();
  result.latest_baseline=r.bound();
  result.registry=r.bound();
  result.manifest=r.bound();
  const auto count=r.integer(2);
  if (!r.okay || (operation!=1 && operation!=2) ||
      (version==2 && (operation!=1 || predecessor_kind!=1 || count!=2)) ||
      (version==3 && predecessor_kind!=2) ||
      count<2 || count>256) return std::nullopt;
  for (std::size_t i=0;r.okay && i<count;++i) {
    RetiredRoleFrameV1 role;
    role.retired_stream={r.integer(8),r.integer(8),r.integer(8),
                         r.integer(8)};
    role.terminal_sequence=r.integer(8);
    role.source_index=static_cast<std::size_t>(r.integer(2));
    role.path=r.path();role.device=r.integer(8);role.inode=r.integer(8);
    result.roles.push_back(std::move(role));
  }
  if (!r.okay || r.at!=r.end ||
      !valid_bound(result.predecessor_archive) ||
      !valid_bound(result.predecessor_baseline) ||
      (result.predecessor_cumulative &&
       !valid_bound(*result.predecessor_cumulative)) ||
      !valid_bound(result.latest_archive) ||
      !valid_bound(result.latest_baseline) ||
      !valid_bound(result.registry) || !valid_bound(result.manifest))
    return std::nullopt;
  for (std::size_t i=0;i<result.roles.size();++i) {
    const auto& role=result.roles[i];
    if (!role.retired_stream.tenant_id ||
        !role.retired_stream.producer_id ||
        !role.retired_stream.partition_key ||
        !role.retired_stream.epoch || !role.terminal_sequence ||
        !valid_path(role.path) || !role.device || !role.inode ||
        (i && !(stream_key(result.roles[i-1].retired_stream)<
                stream_key(role.retired_stream)))) return std::nullopt;
  }
  return result;
}
std::optional<Bytes> encode_frame(const Frame& frame) {
  if (frame.roles.size()<2 || frame.roles.size()>256 ||
      (frame.version==2 &&
       (frame.roles.size()!=2 || frame.operation!=1 ||
        frame.predecessor_cumulative)) ||
      (frame.version==3 && !frame.predecessor_cumulative) ||
      (frame.version!=2 && frame.version!=3) ||
      (frame.operation!=1 && frame.operation!=2)) return std::nullopt;
  Bytes body{'G','H','B','2'};
  put(body,0,4);put(body,frame.version,2);put(body,frame.operation,1);
  if (frame.version==3) put(body,2,1);
  for (const auto& file:{frame.predecessor_archive,
       frame.predecessor_baseline})
    if (!valid_bound(file) || !put_bound(body,file)) return std::nullopt;
  if (frame.predecessor_cumulative &&
      !put_bound(body,*frame.predecessor_cumulative)) return std::nullopt;
  for (const auto& file:{frame.latest_archive,
       frame.latest_baseline,frame.registry,frame.manifest})
    if (!valid_bound(file) || !put_bound(body,file)) return std::nullopt;
  put(body,frame.roles.size(),2);
  for (const auto& role:frame.roles) {
    if (!valid_path(role.path) || role.source_index>UINT16_MAX ||
        !role.device || !role.inode || !role.terminal_sequence)
      return std::nullopt;
    for (const auto value:{role.retired_stream.tenant_id,
         role.retired_stream.producer_id,role.retired_stream.partition_key,
         role.retired_stream.epoch,role.terminal_sequence})
      put(body,value,8);
    put(body,role.source_index,2);
    if (!put_path(body,role.path)) return std::nullopt;
    put(body,role.device,8);put(body,role.inode,8);
  }
  if (body.size()>kMaxFrame-kSealSize-8 ||
      body.size()>std::numeric_limits<std::uint32_t>::max()-8)
    return std::nullopt;
  const auto frame_size=static_cast<std::uint32_t>(body.size()+8);
  for (int shift=24,index=4;shift>=0;shift-=8,++index)
    body[static_cast<std::size_t>(index)]=
        static_cast<std::uint8_t>(frame_size>>shift);
  const auto checksum=crc32(body.data(),body.size());
  put(body,checksum,4);put(body,kMarker,4);
  Bytes seal{'G','H','B','S'};
  put(seal,checksum,4);put(seal,frame_size,4);put(seal,kMarker,4);
  body.insert(body.end(),seal.begin(),seal.end());
  return body;
}
bool verifies_publication_sources(const HistoricalFactArchiveV1& archive,
    const DurableIngressSourceRegistry& registry,
    const std::vector<const execution::ExecutionIngressJournal*>& sources) {
  for (std::size_t i=0;i<sources.size();++i)
    if (!sources[i] || !archive.verify_source_prefix(registry,i,*sources[i],true))
      return false;
  return true;
}
bool preserves_retired_reservations(const HistoricalFactArchiveV1& previous,
                                    const HistoricalFactArchiveV1& latest) {
  const auto& facts=latest.facts();
  for (const auto& old:previous.facts()) {
    if (!old.reconciled_reservation_id) continue;
    const auto key=std::tie(old.source_index,old.sequence);
    const auto found=std::lower_bound(facts.begin(),facts.end(),key,
        [](const auto& fact,const auto& expected) {
          return std::tie(fact.source_index,fact.sequence)<expected;
        });
    if (found==facts.end() ||
        std::tie(found->source_index,found->sequence)!=key ||
        found->reconciled_reservation_id!=old.reconciled_reservation_id)
      return false;
  }
  return true;
}
struct VerifiedPair {
  HistoricalFactArchiveV1 archive;
  MaterializedBaselineFrameV1 baseline;
  RetiredRoleFrameV1 role;
};
bool active_cuts_still_match(
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<ActiveSourcePrefixCutV1>& cuts) {
  for (std::size_t i=0;i<sources.size();++i)
    if (!sources[i]->observed_wal_matches_disk(
            {cuts[i].byte_size,cuts[i].crc32})) return false;
  return true;
}
std::optional<VerifiedPair> inspect_pair(
    const MaterializedBoundFileV1& archive_file,
    const MaterializedBoundFileV1& baseline_file,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& current_manifest) {
  const auto archive=HistoricalFactArchiveV1::recover(
      archive_file.path,archive_file.cut);
  const auto baseline=MaterializedBaselineFormatV1::inspect_frame(
      baseline_file.path,baseline_file.cut);
  if (!archive || !baseline ||
      !HistoricalFactArchiveV1::supports_retired_metadata(
          archive->format_version()) ||
      archive->registry_path()!=registry.path() ||
      !registry.verify_cut(archive->registry_cut(),
                           SourceCutMatchMode::Prefix) ||
      baseline->lineage[3].path!=archive_file.path ||
      baseline->lineage[3].cut!=archive_file.cut ||
      baseline->covered.size()!=archive->sources().size() ||
      !MaterializedBaselineFormatV1::verify_payload_evidence(
          baseline->payload)) return std::nullopt;
  const auto archived_manifest=DurableSourceManifestV1::recover(
      archive->manifest_path());
  if (!archived_manifest ||
      archive->manifest_file()!=archived_manifest->file_identity() ||
      archive->manifest_generation()!=archived_manifest->generation() ||
      (current_manifest.path()!=archived_manifest->path() &&
       !current_manifest.contains_ancestor(*archived_manifest)))
    return std::nullopt;
  for (std::size_t i=0;i<baseline->covered.size();++i)
    if (!same_source(baseline->covered[i],archive->sources()[i].prefix))
      return std::nullopt;
  const std::array<BoundLineageFileV1,3> lineage{{
      {baseline->lineage[0].path,baseline->lineage[0].cut},
      {baseline->lineage[1].path,baseline->lineage[1].cut},
      {baseline->lineage[2].path,baseline->lineage[2].cut}}};
  const auto role=RetiredLineageProofV1::inspect_immutable(
      lineage,baseline->covered);
  if (!role || role->source_index>=archive->sources().size())
    return std::nullopt;
  const auto& source=archive->sources()[role->source_index].prefix;
  if (stream_key(role->retired_stream)!=stream_key(source.stream) ||
      role->path!=source.path || role->device!=source.device ||
      role->inode!=source.inode ||
      role->terminal_sequence!=source.classified_sequence)
    return std::nullopt;
  return VerifiedPair{*archive,*baseline,*role};
}
struct VerifiedChain {
  Frame frame;
  VerifiedPair latest;
  std::vector<RetiredRoleFrameV1> roles;
};
std::optional<VerifiedChain> inspect_chain(
    const HistoricalBaselineReferenceV2& reference,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& manifest,
    std::set<std::pair<std::uint64_t,std::uint64_t>>& seen,
    std::size_t depth) {
  if (depth>256 ||
      !seen.insert({reference.cumulative.cut[0],
                    reference.cumulative.cut[1]}).second)
    return std::nullopt;
  const auto frame=read_frame(reference.cumulative);
  if (!frame || frame->latest_archive.path!=reference.archive.path ||
      frame->latest_archive.cut!=reference.archive.cut ||
      frame->latest_baseline.path!=reference.baseline.path ||
      frame->latest_baseline.cut!=reference.baseline.cut ||
      frame->registry.path!=registry.path()) return std::nullopt;
  const auto latest=inspect_pair(frame->latest_archive,
      frame->latest_baseline,registry,manifest);
  if (!latest || frame->manifest.path!=latest->archive.manifest_path() ||
      exact_cut(frame->manifest.path)!=frame->manifest.cut ||
      frame->registry.cut!=Cut{latest->archive.registry_cut().device,
          latest->archive.registry_cut().inode,
          latest->archive.registry_cut().byte_size,
          latest->archive.registry_cut().prefix_crc32})
    return std::nullopt;
  std::vector<RetiredRoleFrameV1> roles;
  std::optional<RetiredRoleFrameV1> predecessor_latest_role;
  std::size_t predecessor_source_count{};
  if (frame->predecessor_cumulative) {
    const auto predecessor=inspect_chain({frame->predecessor_archive,
        frame->predecessor_baseline,*frame->predecessor_cumulative},
        registry,manifest,seen,depth+1);
    if (!predecessor || !preserves_retired_reservations(
            predecessor->latest.archive,latest->archive))
      return std::nullopt;
    roles=predecessor->roles;
    predecessor_latest_role=predecessor->latest.role;
    predecessor_source_count=predecessor->latest.archive.sources().size();
  } else {
    const auto predecessor=inspect_pair(frame->predecessor_archive,
        frame->predecessor_baseline,registry,manifest);
    if (!predecessor || !preserves_retired_reservations(
            predecessor->archive,latest->archive))
      return std::nullopt;
    roles.push_back(predecessor->role);
    predecessor_latest_role=predecessor->role;
    predecessor_source_count=predecessor->archive.sources().size();
  }
  if (predecessor_source_count>latest->archive.sources().size())
    return std::nullopt;
  if (frame->operation==1) {
    if (roles.size()>=256) return std::nullopt;
    for (const auto& existing:roles)
      if (stream_key(existing.retired_stream)==
          stream_key(latest->role.retired_stream)) return std::nullopt;
    roles.push_back(latest->role);
    std::sort(roles.begin(),roles.end(),[](const auto& a,const auto& b) {
      return stream_key(a.retired_stream)<stream_key(b.retired_stream);
    });
  } else if (!predecessor_latest_role ||
             !same_role(*predecessor_latest_role,latest->role)) {
    return std::nullopt;
  }
  if (frame->roles.size()!=roles.size()) return std::nullopt;
  for (std::size_t i=0;i<roles.size();++i)
    if (!same_role(frame->roles[i],roles[i])) return std::nullopt;
  return VerifiedChain{*frame,*latest,std::move(roles)};
}
} // namespace

std::optional<CumulativeBaselineFormatV2>
CumulativeBaselineFormatV2::publish_extend(
    const std::filesystem::path& path,
    const HistoricalBaselineReferenceV1& predecessor,
    const HistoricalBaselineReferenceV1& latest,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& manifest,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    std::function<int(int)> before_sync,
    std::function<bool()> post_seal_check) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!valid_path(path) || !manifest.matches(registry) ||
      sources.size()!=registry.sources().size() ||
      !HistoricalFactArchiveV1::supports_retired_metadata(
          predecessor.archive_version) ||
      !HistoricalFactArchiveV1::supports_retired_metadata(
          latest.archive_version) ||
      predecessor.baseline_version!=1 || latest.baseline_version!=1)
    return std::nullopt;
  const auto old_archive=HistoricalFactArchiveV1::recover(
      predecessor.archive_path,predecessor.archive_cut);
  const auto new_archive=HistoricalFactArchiveV1::recover(
      latest.archive_path,latest.archive_cut);
  const auto old_frame=MaterializedBaselineFormatV1::inspect_frame(
      predecessor.baseline_path,predecessor.baseline_cut);
  const auto new_frame=MaterializedBaselineFormatV1::inspect_frame(
      latest.baseline_path,latest.baseline_cut);
  const auto registry_cut=registry.capture_cut();
  const auto manifest_cut=exact_cut(manifest.path());
  if (!old_archive || !new_archive || !old_frame || !new_frame ||
      old_archive->format_version()!=predecessor.archive_version ||
      new_archive->format_version()!=latest.archive_version ||
      !registry_cut || !manifest_cut ||
      new_archive->registry_path()!=registry.path() ||
      !registry.verify_cut(new_archive->registry_cut(),
                           SourceCutMatchMode::Exact) ||
      old_frame->lineage[3].path!=old_archive->path() ||
      old_frame->lineage[3].cut!=old_archive->bound_cut() ||
      new_frame->lineage[3].path!=new_archive->path() ||
      new_frame->lineage[3].cut!=new_archive->bound_cut() ||
      old_frame->covered.size()!=old_archive->sources().size() ||
      new_frame->covered.size()!=new_archive->sources().size() ||
      new_archive->sources().size()!=sources.size()) return std::nullopt;
  const auto verified_v1=[&](const HistoricalFactArchiveV1& archive,
      const MaterializedBaselineFrameV1& frame,
      const std::filesystem::path& baseline_path) {
    const auto proof=RetiredLineageProofV1::recover(
        frame.lineage[0].path,frame.lineage[1].path,
        frame.lineage[2].path,archive,registry,manifest,
        frame.lineage[2].cut);
    return proof && MaterializedBaselineFormatV1::recover(
        baseline_path,frame.self_cut,*proof,archive,registry,manifest);
  };
  if (!verified_v1(*old_archive,*old_frame,predecessor.baseline_path) ||
      !verified_v1(*new_archive,*new_frame,latest.baseline_path))
    return std::nullopt;
  for (std::size_t i=0;i<sources.size();++i) {
    if (!sources[i]) return std::nullopt;
    const auto current=capture_active_source_prefix_v1(registry,*sources[i]);
    if (!current ||
        !same_source(*current,new_archive->sources()[i].prefix) ||
        !new_archive->verify_source_prefix(registry,i,*sources[i]))
      return std::nullopt;
  }
  const std::array<BoundLineageFileV1,3> old_lineage{{
      {old_frame->lineage[0].path,old_frame->lineage[0].cut},
      {old_frame->lineage[1].path,old_frame->lineage[1].cut},
      {old_frame->lineage[2].path,old_frame->lineage[2].cut}}};
  const std::array<BoundLineageFileV1,3> new_lineage{{
      {new_frame->lineage[0].path,new_frame->lineage[0].cut},
      {new_frame->lineage[1].path,new_frame->lineage[1].cut},
      {new_frame->lineage[2].path,new_frame->lineage[2].cut}}};
  const auto old_role=RetiredLineageProofV1::inspect_immutable(
      old_lineage,old_frame->covered);
  const auto new_role=RetiredLineageProofV1::inspect_immutable(
      new_lineage,new_frame->covered);
  if (!old_role || !new_role ||
      stream_key(old_role->retired_stream)==
          stream_key(new_role->retired_stream)) return std::nullopt;
  Frame frame;
  frame.predecessor_archive={predecessor.archive_path,
                             predecessor.archive_cut};
  frame.predecessor_baseline={predecessor.baseline_path,
                              predecessor.baseline_cut};
  frame.latest_archive={latest.archive_path,latest.archive_cut};
  frame.latest_baseline={latest.baseline_path,latest.baseline_cut};
  frame.registry={registry.path(),{new_archive->registry_cut().device,
      new_archive->registry_cut().inode,
      new_archive->registry_cut().byte_size,
      new_archive->registry_cut().prefix_crc32}};
  frame.manifest={manifest.path(),*manifest_cut};
  frame.roles={*old_role,*new_role};
  std::sort(frame.roles.begin(),frame.roles.end(),
      [](const auto& a,const auto& b) {
        return stream_key(a.retired_stream)<stream_key(b.retired_stream);
      });
  const auto bytes=encode_frame(frame);
  if (!bytes) return std::nullopt;
  const int fd=::open(path.c_str(),
                      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  if (fd<0) return std::nullopt;
  const std::size_t body_size=bytes->size()-kSealSize;
  const Bytes body(bytes->begin(),bytes->begin()+
      static_cast<std::ptrdiff_t>(body_size));
  const Bytes seal(bytes->begin()+static_cast<std::ptrdiff_t>(body_size),
                   bytes->end());
  bool okay=write_all(fd,body) &&
      (!before_sync || before_sync(fd)==0) && ::fsync(fd)==0 &&
      sync_parent(path);
  if (okay) okay=(!before_sync || before_sync(fd)==0) &&
      verifies_publication_sources(*new_archive,registry,sources) &&
      write_all(fd,seal) && ::fsync(fd)==0 && sync_parent(path);
  const auto self=okay ? exact_cut(path) : std::nullopt;
  std::optional<CumulativeBaselineFormatV2> result;
  if (self) result=recover({frame.latest_archive,frame.latest_baseline,
                           {path,*self},latest.archive_version},registry,manifest,
      [&]() {
        std::vector<const execution::ExecutionIngressJournal*> active;
        for (std::size_t i=0;i<sources.size();++i)
          if (i!=old_role->source_index && i!=new_role->source_index)
            active.push_back(sources[i]);
        return active;
      }());
  okay=okay && result.has_value() && post_seal_passes(post_seal_check) &&
      verifies_publication_sources(*new_archive,registry,sources);
  if (!okay && ::ftruncate(fd,static_cast<off_t>(body_size))==0 &&
      ::fsync(fd)==0) (void)sync_parent(path);
  ::close(fd);
  return okay ? result : std::nullopt;
}

std::optional<CumulativeBaselineFormatV2>
publish_chained(
    const std::filesystem::path& path,
    const HistoricalBaselineReferenceV2& predecessor,
    const HistoricalBaselineReferenceV1& latest,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& manifest,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    std::uint8_t operation,
    std::function<int(int)> before_sync,
    std::function<bool()> post_seal_check) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!valid_path(path) || !manifest.matches(registry) ||
      sources.size()!=registry.sources().size() ||
      (operation!=1 && operation!=2) ||
      !HistoricalFactArchiveV1::supports_retired_metadata(
          latest.archive_version) || latest.baseline_version!=1)
    return std::nullopt;
  std::set<std::size_t> prior_indices;
  const auto prior_frame=read_frame(predecessor.cumulative);
  if (!prior_frame) return std::nullopt;
  for (const auto& role:prior_frame->roles)
    if (!prior_indices.insert(role.source_index).second ||
        role.source_index>=sources.size()) return std::nullopt;
  std::vector<const execution::ExecutionIngressJournal*> prior_active;
  for (std::size_t i=0;i<sources.size();++i)
    if (!prior_indices.contains(i)) prior_active.push_back(sources[i]);
  const auto verified_predecessor=CumulativeBaselineFormatV2::recover(
      predecessor,registry,manifest,prior_active);
  const auto archive=HistoricalFactArchiveV1::recover(
      latest.archive_path,latest.archive_cut);
  const auto baseline=MaterializedBaselineFormatV1::inspect_frame(
      latest.baseline_path,latest.baseline_cut);
  const auto manifest_cut=exact_cut(manifest.path());
  if (!verified_predecessor || !archive || !baseline || !manifest_cut ||
      archive->format_version()!=latest.archive_version ||
      archive->sources().size()!=sources.size() ||
      !registry.verify_cut(archive->registry_cut(),SourceCutMatchMode::Exact))
    return std::nullopt;
  const auto proof=RetiredLineageProofV1::recover(
      baseline->lineage[0].path,baseline->lineage[1].path,
      baseline->lineage[2].path,*archive,registry,manifest,
      baseline->lineage[2].cut);
  if (!proof || !MaterializedBaselineFormatV1::recover(
          latest.baseline_path,latest.baseline_cut,*proof,*archive,
          registry,manifest)) return std::nullopt;
  const auto latest_pair=inspect_pair({latest.archive_path,latest.archive_cut},
      {latest.baseline_path,latest.baseline_cut},registry,manifest);
  const auto prior_pair=inspect_pair(predecessor.archive,
      predecessor.baseline,registry,manifest);
  if (!latest_pair || !prior_pair ||
      (operation==1 &&
       verified_predecessor->retired_sources().size()>=256))
    return std::nullopt;
  if (operation==1) {
    for (const auto& role:verified_predecessor->retired_sources())
      if (stream_key(role.retired_stream)==
              stream_key(latest_pair->role.retired_stream) ||
          role.source_index==latest_pair->role.source_index)
        return std::nullopt;
  } else if (!same_role(prior_pair->role,latest_pair->role)) {
    return std::nullopt;
  }
  for (std::size_t i=0;i<sources.size();++i) {
    if (!sources[i]) return std::nullopt;
    const auto current=capture_active_source_prefix_v1(registry,*sources[i]);
    if (!current || !same_source(*current,archive->sources()[i].prefix) ||
        !archive->verify_source_prefix(registry,i,*sources[i]))
      return std::nullopt;
  }
  Frame frame;
  frame.version=3;
  frame.operation=operation;
  frame.predecessor_archive=predecessor.archive;
  frame.predecessor_baseline=predecessor.baseline;
  frame.predecessor_cumulative=predecessor.cumulative;
  frame.latest_archive={latest.archive_path,latest.archive_cut};
  frame.latest_baseline={latest.baseline_path,latest.baseline_cut};
  frame.registry={registry.path(),{archive->registry_cut().device,
      archive->registry_cut().inode,archive->registry_cut().byte_size,
      archive->registry_cut().prefix_crc32}};
  frame.manifest={manifest.path(),*manifest_cut};
  frame.roles=verified_predecessor->retired_sources();
  if (operation==1) frame.roles.push_back(latest_pair->role);
  std::sort(frame.roles.begin(),frame.roles.end(),
      [](const auto& a,const auto& b) {
        return stream_key(a.retired_stream)<stream_key(b.retired_stream);
      });
  const auto bytes=encode_frame(frame);
  if (!bytes) return std::nullopt;
  const int fd=::open(path.c_str(),
                      O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
  if (fd<0) return std::nullopt;
  const std::size_t body_size=bytes->size()-kSealSize;
  const Bytes body(bytes->begin(),bytes->begin()+
      static_cast<std::ptrdiff_t>(body_size));
  const Bytes seal(bytes->begin()+static_cast<std::ptrdiff_t>(body_size),
                   bytes->end());
  bool okay=write_all(fd,body) &&
      (!before_sync || before_sync(fd)==0) && ::fsync(fd)==0 &&
      sync_parent(path);
  if (okay) okay=(!before_sync || before_sync(fd)==0) &&
      verifies_publication_sources(*archive,registry,sources) &&
      write_all(fd,seal) && ::fsync(fd)==0 && sync_parent(path);
  const auto self=okay ? exact_cut(path) : std::nullopt;
  std::optional<CumulativeBaselineFormatV2> result;
  if (self) {
    std::set<std::size_t> retired;
    for (const auto& role:frame.roles) retired.insert(role.source_index);
    std::vector<const execution::ExecutionIngressJournal*> active;
    for (std::size_t i=0;i<sources.size();++i)
      if (!retired.contains(i)) active.push_back(sources[i]);
    result=CumulativeBaselineFormatV2::recover(
        {frame.latest_archive,frame.latest_baseline,{path,*self},
         latest.archive_version,1,3},
        registry,manifest,active);
  }
  okay=okay && result.has_value() && post_seal_passes(post_seal_check) &&
      verifies_publication_sources(*archive,registry,sources);
  if (!okay && ::ftruncate(fd,static_cast<off_t>(body_size))==0 &&
      ::fsync(fd)==0) (void)sync_parent(path);
  ::close(fd);
  return okay ? result : std::nullopt;
}

std::optional<CumulativeBaselineFormatV2>
CumulativeBaselineFormatV2::publish_extend(
    const std::filesystem::path& path,
    const HistoricalBaselineReferenceV2& predecessor,
    const HistoricalBaselineReferenceV1& latest,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& manifest,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    std::function<int(int)> before_sync,
    std::function<bool()> post_seal_check) {
  return publish_chained(path,predecessor,latest,registry,manifest,sources,
                         1,std::move(before_sync),
                         std::move(post_seal_check));
}

std::optional<CumulativeBaselineFormatV2>
CumulativeBaselineFormatV2::publish_refresh(
    const std::filesystem::path& path,
    const HistoricalBaselineReferenceV2& predecessor,
    const HistoricalBaselineReferenceV1& latest,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& manifest,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    std::function<int(int)> before_sync,
    std::function<bool()> post_seal_check) {
  return publish_chained(path,predecessor,latest,registry,manifest,sources,
                         2,std::move(before_sync),
                         std::move(post_seal_check));
}

std::optional<CumulativeBaselineFormatV2>
CumulativeBaselineFormatV2::recover(
    const HistoricalBaselineReferenceV2& reference,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& manifest,
    const std::vector<const execution::ExecutionIngressJournal*>&
        active_sources) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (!HistoricalFactArchiveV1::supports_retired_metadata(
          reference.archive_version) || reference.baseline_version!=1 ||
      (reference.cumulative_version!=2 &&
       reference.cumulative_version!=3)) return std::nullopt;
  const auto top_frame=read_frame(reference.cumulative);
  if (!top_frame || top_frame->version!=reference.cumulative_version)
    return std::nullopt;
  if (top_frame->version==3) {
    const auto registry_cut=registry.capture_cut();
    std::set<std::pair<std::uint64_t,std::uint64_t>> seen;
    const auto chain=inspect_chain(reference,registry,manifest,seen,1);
    if (!registry_cut || !chain || !manifest.matches(registry) ||
        chain->latest.archive.sources().size()>registry_cut->sources.size() ||
        chain->roles.size()>registry_cut->sources.size())
      return std::nullopt;
    const auto& archive=chain->latest.archive;
    if (archive.format_version()!=reference.archive_version)
      return std::nullopt;
    for (std::size_t i=0;i<archive.sources().size();++i) {
      const auto& saved=archive.sources()[i].prefix;
      const auto& current=registry_cut->sources[i];
      if (stream_key(saved.stream)!=stream_key(current.stream) ||
          saved.path!=current.path || saved.device!=current.device ||
          saved.inode!=current.inode) return std::nullopt;
    }
    std::set<std::size_t> retired_indices;
    for (const auto& role:chain->roles) {
      if (role.source_index>=archive.sources().size() ||
          !retired_indices.insert(role.source_index).second)
        return std::nullopt;
      const auto& saved=archive.sources()[role.source_index];
      if (stream_key(role.retired_stream)!=
              stream_key(saved.prefix.stream) ||
          role.path!=saved.prefix.path ||
          role.device!=saved.prefix.device ||
          role.inode!=saved.prefix.inode ||
          role.terminal_sequence!=saved.prefix.classified_sequence ||
          !metadata_matches(saved)) return std::nullopt;
    }
    if (active_sources.size()!=registry_cut->sources.size()-
                                   chain->roles.size()) return std::nullopt;
    std::vector<ActiveSourcePrefixCutV1> active_cuts;
    std::size_t active_at{};
    for (std::size_t i=0;i<registry_cut->sources.size();++i) {
      if (retired_indices.contains(i)) continue;
      const auto* source=active_sources[active_at++];
      if (!source) return std::nullopt;
      const auto current=capture_active_source_prefix_v1(registry,*source);
      if (!current ||
          stream_key(current->stream)!=
              stream_key(registry_cut->sources[i].stream) ||
          current->path!=registry_cut->sources[i].path ||
          current->device!=registry_cut->sources[i].device ||
          current->inode!=registry_cut->sources[i].inode ||
          (i<archive.sources().size() &&
           !archive.verify_source_prefix(registry,i,*source)))
        return std::nullopt;
      active_cuts.push_back(*current);
    }
    active_at=0;
    for (std::size_t i=0;i<registry_cut->sources.size();++i) {
      if (retired_indices.contains(i)) continue;
      const auto current=capture_active_source_prefix_v1(
          registry,*active_sources[active_at]);
      if (!current || !same_source(*current,active_cuts[active_at]))
        return std::nullopt;
      ++active_at;
    }
    std::set<std::pair<std::uint64_t,std::uint64_t>> final_seen;
    const auto final_chain=inspect_chain(reference,registry,manifest,
                                         final_seen,1);
    if (!final_chain ||
        !registry.verify_cut(*registry_cut,SourceCutMatchMode::Exact) ||
        !manifest.matches(registry) ||
        final_chain->roles.size()!=chain->roles.size())
      return std::nullopt;
    for (std::size_t i=0;i<chain->roles.size();++i)
      if (!same_role(chain->roles[i],final_chain->roles[i]) ||
          !metadata_matches(archive.sources()[chain->roles[i].source_index]))
        return std::nullopt;
    if (!active_cuts_still_match(active_sources,active_cuts))
      return std::nullopt;
    CumulativeBaselineFormatV2 result;
    result.reference_=reference;
    result.retired_=chain->roles;
    return result;
  }
  const auto frame=read_frame(reference.cumulative);
  const auto registry_cut=registry.capture_cut();
  if (!frame || !registry_cut ||
      frame->latest_archive.path!=reference.archive.path ||
      frame->latest_archive.cut!=reference.archive.cut ||
      frame->latest_baseline.path!=reference.baseline.path ||
      frame->latest_baseline.cut!=reference.baseline.cut ||
      !manifest.matches(registry) ||
      frame->manifest.path.empty() ||
      exact_cut(frame->manifest.path)!=frame->manifest.cut)
    return std::nullopt;
  const auto old_archive=HistoricalFactArchiveV1::recover(
      frame->predecessor_archive.path,frame->predecessor_archive.cut);
  const auto new_archive=HistoricalFactArchiveV1::recover(
      frame->latest_archive.path,frame->latest_archive.cut);
  const auto old_baseline=MaterializedBaselineFormatV1::inspect_frame(
      frame->predecessor_baseline.path,frame->predecessor_baseline.cut);
  const auto new_baseline=MaterializedBaselineFormatV1::inspect_frame(
      frame->latest_baseline.path,frame->latest_baseline.cut);
  if (!old_archive || !new_archive || !old_baseline || !new_baseline ||
      !HistoricalFactArchiveV1::supports_retired_metadata(
          old_archive->format_version()) ||
      new_archive->format_version()!=reference.archive_version ||
      !preserves_retired_reservations(*old_archive,*new_archive) ||
      old_baseline->lineage[3].path!=old_archive->path() ||
      old_baseline->lineage[3].cut!=old_archive->bound_cut() ||
      new_baseline->lineage[3].path!=new_archive->path() ||
      new_baseline->lineage[3].cut!=new_archive->bound_cut() ||
      old_baseline->covered.size()!=old_archive->sources().size() ||
      new_baseline->covered.size()!=new_archive->sources().size() ||
      old_archive->sources().size()>new_archive->sources().size() ||
      new_archive->sources().size()>registry_cut->sources.size() ||
      !MaterializedBaselineFormatV1::verify_payload_evidence(
          old_baseline->payload) ||
      !MaterializedBaselineFormatV1::verify_payload_evidence(
          new_baseline->payload)) return std::nullopt;
  const auto archived_manifest=DurableSourceManifestV1::recover(
      new_archive->manifest_path());
  if (!archived_manifest ||
      new_archive->manifest_path()!=frame->manifest.path ||
      new_archive->manifest_file()!=archived_manifest->file_identity() ||
      new_archive->manifest_generation()!=archived_manifest->generation() ||
      (manifest.path()!=archived_manifest->path() &&
       !manifest.contains_ancestor(*archived_manifest)) ||
      new_archive->registry_path()!=registry.path() ||
      frame->registry.path!=registry.path() ||
      frame->registry.cut!=Cut{new_archive->registry_cut().device,
          new_archive->registry_cut().inode,
          new_archive->registry_cut().byte_size,
          new_archive->registry_cut().prefix_crc32} ||
      !registry.verify_cut(new_archive->registry_cut(),
                           SourceCutMatchMode::Prefix)) return std::nullopt;
  for (std::size_t i=0;i<old_archive->sources().size();++i)
    if (!same_source(old_baseline->covered[i],
                     old_archive->sources()[i].prefix)) return std::nullopt;
  for (std::size_t i=0;i<new_archive->sources().size();++i)
    if (!same_source(new_baseline->covered[i],
                     new_archive->sources()[i].prefix)) return std::nullopt;
  const std::array<BoundLineageFileV1,3> old_lineage{{
      {old_baseline->lineage[0].path,old_baseline->lineage[0].cut},
      {old_baseline->lineage[1].path,old_baseline->lineage[1].cut},
      {old_baseline->lineage[2].path,old_baseline->lineage[2].cut}}};
  const std::array<BoundLineageFileV1,3> new_lineage{{
      {new_baseline->lineage[0].path,new_baseline->lineage[0].cut},
      {new_baseline->lineage[1].path,new_baseline->lineage[1].cut},
      {new_baseline->lineage[2].path,new_baseline->lineage[2].cut}}};
  const auto old_role=RetiredLineageProofV1::inspect_immutable(
      old_lineage,old_baseline->covered);
  const auto new_role=RetiredLineageProofV1::inspect_immutable(
      new_lineage,new_baseline->covered);
  if (!old_role || !new_role ||
      stream_key(old_role->retired_stream)==
          stream_key(new_role->retired_stream)) return std::nullopt;
  std::vector<RetiredRoleFrameV1> roles{*old_role,*new_role};
  std::sort(roles.begin(),roles.end(),[](const auto& a,const auto& b) {
    return stream_key(a.retired_stream)<stream_key(b.retired_stream);
  });
  for (std::size_t i=0;i<roles.size();++i)
    if (!same_role(roles[i],frame->roles[i])) return std::nullopt;
  std::set<std::size_t> retired_indices;
  for (const auto& role:roles) {
    if (role.source_index>=new_archive->sources().size() ||
        !retired_indices.insert(role.source_index).second)
      return std::nullopt;
    const auto& archived=new_archive->sources()[role.source_index];
    const auto& registered=registry_cut->sources[role.source_index];
    if (stream_key(role.retired_stream)!=
            stream_key(archived.prefix.stream) ||
        stream_key(role.retired_stream)!=stream_key(registered.stream) ||
        role.path!=archived.prefix.path || role.path!=registered.path ||
        role.device!=archived.prefix.device ||
        role.device!=registered.device ||
        role.inode!=archived.prefix.inode ||
        role.inode!=registered.inode ||
        role.terminal_sequence!=archived.prefix.classified_sequence ||
        !metadata_matches(archived)) return std::nullopt;
  }
  if (active_sources.size()!=registry_cut->sources.size()-roles.size())
    return std::nullopt;
  std::vector<ActiveSourcePrefixCutV1> active_cuts;
  std::size_t active_at{};
  for (std::size_t i=0;i<registry_cut->sources.size();++i) {
    if (retired_indices.contains(i)) continue;
    const auto* source=active_sources[active_at++];
    if (!source) return std::nullopt;
    const auto captured=capture_active_source_prefix_v1(registry,*source);
    if (!captured ||
        stream_key(captured->stream)!=
            stream_key(registry_cut->sources[i].stream) ||
        captured->path!=registry_cut->sources[i].path ||
        captured->device!=registry_cut->sources[i].device ||
        captured->inode!=registry_cut->sources[i].inode ||
        (i<new_archive->sources().size() &&
         !new_archive->verify_source_prefix(registry,i,*source)))
      return std::nullopt;
    active_cuts.push_back(*captured);
  }
  active_at=0;
  for (std::size_t i=0;i<registry_cut->sources.size();++i) {
    if (retired_indices.contains(i)) continue;
    const auto* source=active_sources[active_at];
    const auto recaptured=capture_active_source_prefix_v1(registry,*source);
    if (!recaptured || !same_source(*recaptured,active_cuts[active_at]))
      return std::nullopt;
    ++active_at;
  }
  if (!read_frame(reference.cumulative) ||
      !HistoricalFactArchiveV1::recover(
          frame->predecessor_archive.path,frame->predecessor_archive.cut) ||
      !HistoricalFactArchiveV1::recover(
          frame->latest_archive.path,frame->latest_archive.cut) ||
      !MaterializedBaselineFormatV1::inspect_frame(
          frame->predecessor_baseline.path,
          frame->predecessor_baseline.cut) ||
      !MaterializedBaselineFormatV1::inspect_frame(
          frame->latest_baseline.path,frame->latest_baseline.cut) ||
      exact_cut(frame->manifest.path)!=frame->manifest.cut ||
      !registry.verify_cut(*registry_cut,SourceCutMatchMode::Exact) ||
      !manifest.matches(registry) ||
      !MaterializedBaselineFormatV1::verify_payload_evidence(
          new_baseline->payload)) return std::nullopt;
  for (const auto& role:roles)
    if (!metadata_matches(new_archive->sources()[role.source_index]))
      return std::nullopt;
  if (!active_cuts_still_match(active_sources,active_cuts))
    return std::nullopt;
  CumulativeBaselineFormatV2 result;
  result.reference_=reference;
  result.retired_=std::move(roles);
  return result;
}

} // namespace gtrader::execution_flow

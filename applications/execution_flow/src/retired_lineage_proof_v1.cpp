#include <gtrader/execution_flow/retired_lineage_proof_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace gtrader::execution_flow {
namespace {
using Bytes=std::vector<std::uint8_t>;
using Cut=std::array<std::uint64_t,4>;
constexpr std::uint32_t kMarker=0x434f4d54;
constexpr std::size_t kMaxFrame=2*1024*1024;

bool valid_path(const std::filesystem::path& path) {
  return !path.empty() && path.is_absolute() &&
      path.lexically_normal()==path && path.native().size()<=4096;
}
std::uint32_t crc32(const std::uint8_t* data,std::size_t size) {
  std::uint32_t value=0xffffffffU;
  for (std::size_t i=0;i<size;++i) {
    value^=data[i];
    for (int bit=0;bit<8;++bit)
      value=(value>>1U)^(0xedb88320U&(0U-(value&1U)));
  }
  return ~value;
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
bool sync_parent(const std::filesystem::path& path) {
  const int fd=::open(path.parent_path().c_str(),
                      O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if (fd<0) return false;
  const bool okay=::fsync(fd)==0;
  ::close(fd);
  return okay;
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
struct Frame { Bytes bytes; Cut cut{}; };
std::optional<Frame> read_frame(const std::filesystem::path& path,
                                const std::array<char,4>& magic,
                                std::uint16_t version,
                                std::optional<Cut> expected={}) {
  if (!valid_path(path)) return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  struct stat before{},after{};
  bool okay=named(fd,path,before) && before.st_size>=18 &&
      before.st_size<=static_cast<off_t>(kMaxFrame);
  Bytes bytes;
  if (okay) {
    bytes.resize(static_cast<std::size_t>(before.st_size));
    okay=read_all(fd,bytes) && ::fsync(fd)==0 && sync_parent(path) &&
        named(fd,path,after) && stable(before,after);
  }
  ::close(fd);
  if (!okay || !std::equal(magic.begin(),magic.end(),bytes.begin()))
    return std::nullopt;
  const auto length=(static_cast<std::uint32_t>(bytes[4])<<24U)|
      (static_cast<std::uint32_t>(bytes[5])<<16U)|
      (static_cast<std::uint32_t>(bytes[6])<<8U)|bytes[7];
  const auto encoded_version=static_cast<std::uint16_t>(
      (static_cast<unsigned>(bytes[8])<<8U)|bytes[9]);
  const auto stored_crc=(static_cast<std::uint32_t>(bytes[bytes.size()-8])<<24U)|
      (static_cast<std::uint32_t>(bytes[bytes.size()-7])<<16U)|
      (static_cast<std::uint32_t>(bytes[bytes.size()-6])<<8U)|
      bytes[bytes.size()-5];
  const auto marker=(static_cast<std::uint32_t>(bytes[bytes.size()-4])<<24U)|
      (static_cast<std::uint32_t>(bytes[bytes.size()-3])<<16U)|
      (static_cast<std::uint32_t>(bytes[bytes.size()-2])<<8U)|
      bytes[bytes.size()-1];
  if (length!=bytes.size() || encoded_version!=version ||
      marker!=kMarker || stored_crc!=crc32(bytes.data(),bytes.size()-8))
    return std::nullopt;
  const Cut cut{static_cast<std::uint64_t>(before.st_dev),
      static_cast<std::uint64_t>(before.st_ino),bytes.size(),
      crc32(bytes.data(),bytes.size())};
  if (expected && *expected!=cut) return std::nullopt;
  return Frame{std::move(bytes),cut};
}
struct BoundFile { std::filesystem::path path; Cut cut{}; };
struct Reader {
  const Bytes& bytes;
  std::size_t at{},end{};
  std::optional<std::uint64_t> integer(std::size_t width) {
    if (width>8 || at>end || width>end-at) return std::nullopt;
    std::uint64_t value{};
    for (std::size_t i=0;i<width;++i) value=(value<<8U)|bytes[at++];
    return value;
  }
  std::optional<std::filesystem::path> path() {
    const auto size=integer(2);
    if (!size || !*size || *size>4096 || *size>end-at) return std::nullopt;
    const std::string name(bytes.begin()+static_cast<std::ptrdiff_t>(at),
        bytes.begin()+static_cast<std::ptrdiff_t>(at+*size));
    at+=static_cast<std::size_t>(*size);
    const std::filesystem::path result(name);
    if (name.find('\0')!=std::string::npos || !valid_path(result))
      return std::nullopt;
    return result;
  }
  std::optional<Cut> cut() {
    Cut result{};
    for (auto& value:result) {
      const auto part=integer(8);
      if (!part) return std::nullopt;
      value=*part;
    }
    if (!result[0] || !result[1] || result[3]>UINT32_MAX)
      return std::nullopt;
    return result;
  }
  std::optional<BoundFile> file() {
    const auto name=path();
    const auto position=cut();
    if (!name || !position) return std::nullopt;
    return BoundFile{*name,*position};
  }
  std::optional<execution::IngressStreamV1> stream() {
    const auto tenant=integer(8),producer=integer(8),
        partition=integer(8),epoch=integer(8);
    if (!tenant || !producer || !partition || !epoch || !*tenant ||
        !*producer || !*partition || !*epoch) return std::nullopt;
    return execution::IngressStreamV1{*tenant,*producer,*partition,*epoch};
  }
  bool done() const { return at==end; }
};
auto key(const execution::IngressStreamV1& source) {
  return std::tuple{source.tenant_id,source.producer_id,
                    source.partition_key,source.epoch};
}
bool prefix_matches(const BoundFile& file,bool exact) {
  if (!valid_path(file.path) || !file.cut[0] || !file.cut[1] ||
      file.cut[3]>UINT32_MAX || file.cut[2]>static_cast<std::uint64_t>(LLONG_MAX))
    return false;
  const int fd=::open(file.path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return false;
  struct stat before{},after{};
  bool okay=named(fd,file.path,before) && before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_dev)==file.cut[0] &&
      static_cast<std::uint64_t>(before.st_ino)==file.cut[1] &&
      static_cast<std::uint64_t>(before.st_size)>=file.cut[2] &&
      (!exact || static_cast<std::uint64_t>(before.st_size)==file.cut[2]);
  std::array<std::uint8_t,8192> buffer{};
  std::uint32_t running=0xffffffffU;
  for (std::uint64_t at=0;okay && at<file.cut[2];) {
    const auto count=static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(),file.cut[2]-at));
    const auto n=::pread(fd,buffer.data(),count,static_cast<off_t>(at));
    if (n<0 && errno==EINTR) continue;
    if (n<=0) { okay=false; break; }
    for (ssize_t i=0;i<n;++i) {
      running^=buffer[static_cast<std::size_t>(i)];
      for (int bit=0;bit<8;++bit)
        running=(running>>1U)^(0xedb88320U&(0U-(running&1U)));
    }
    at+=static_cast<std::uint64_t>(n);
  }
  okay=okay && named(fd,file.path,after) && stable(before,after) &&
      ~running==static_cast<std::uint32_t>(file.cut[3]);
  ::close(fd);
  return okay;
}
bool metadata_matches(const BoundFile& file,bool exact,
    const std::array<std::uint64_t,4>& captured_times) {
  if (!valid_path(file.path) || !file.cut[0] || !file.cut[1] ||
      file.cut[3]>UINT32_MAX ||
      file.cut[2]>static_cast<std::uint64_t>(LLONG_MAX)) return false;
  struct stat before{},after{};
  if (::lstat(file.path.c_str(),&before)!=0 ||
      !S_ISREG(before.st_mode) || before.st_size<0 ||
      static_cast<std::uint64_t>(before.st_dev)!=file.cut[0] ||
      static_cast<std::uint64_t>(before.st_ino)!=file.cut[1] ||
      static_cast<std::uint64_t>(before.st_size)<file.cut[2] ||
      (exact && static_cast<std::uint64_t>(before.st_size)!=file.cut[2]) ||
      ::lstat(file.path.c_str(),&after)!=0) return false;
  if (!stable(before,after)) return false;
#ifdef __APPLE__
  return captured_times==std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(before.st_mtimespec.tv_sec),
      static_cast<std::uint64_t>(before.st_mtimespec.tv_nsec),
      static_cast<std::uint64_t>(before.st_ctimespec.tv_sec),
      static_cast<std::uint64_t>(before.st_ctimespec.tv_nsec)};
#else
  return captured_times==std::array<std::uint64_t,4>{
      static_cast<std::uint64_t>(before.st_mtim.tv_sec),
      static_cast<std::uint64_t>(before.st_mtim.tv_nsec),
      static_cast<std::uint64_t>(before.st_ctim.tv_sec),
      static_cast<std::uint64_t>(before.st_ctim.tv_nsec)};
#endif
}
struct SourceEvidence {
  execution::IngressStreamV1 stream;
  BoundFile wal;
  std::uint64_t sequence{};
};
struct TransitionEvidence {
  std::uint64_t generation{};
  BoundFile manifest,registry,candidate,producer,oms,risk;
  BoundFile risk_checkpoint,position_checkpoint;
  std::vector<SourceEvidence> sources;
};
std::optional<TransitionEvidence> parse_transition(const Frame& frame) {
  const auto& bytes=frame.bytes;
  if (bytes.size()<23 || !std::equal(bytes.begin()+10,bytes.begin()+15,
                                     std::array<char,5>{'G','T','R','E','1'}.begin()))
    return std::nullopt;
  Reader r{bytes,15,bytes.size()-8};
  TransitionEvidence value;
  const auto generation=r.integer(8);
  const auto manifest=r.file(),registry=r.file();
  const auto count=r.integer(2);
  if (!generation || !*generation || !manifest || !registry ||
      !count || !*count || *count>256) return std::nullopt;
  value.generation=*generation;
  value.manifest=*manifest;value.registry=*registry;
  for (std::size_t i=0;i<*count;++i) {
    const auto stream=r.stream();
    const auto wal=r.file();
    const auto durable=r.integer(8),classified=r.integer(8);
    if (!stream || !wal || !durable || !classified ||
        *durable!=*classified) return std::nullopt;
    value.sources.push_back({*stream,*wal,*durable});
  }
  const auto candidate=r.file(),producer=r.file(),oms=r.file(),risk=r.file();
  const auto risk_checkpoint=r.file(),position_checkpoint=r.file();
  if (!candidate || !producer || !oms || !risk || !risk_checkpoint ||
      !position_checkpoint) return std::nullopt;
  value.candidate=*candidate;value.producer=*producer;
  value.oms=*oms;value.risk=*risk;
  value.risk_checkpoint=*risk_checkpoint;
  value.position_checkpoint=*position_checkpoint;
  const auto risk_count=r.integer(2);
  if (!risk_count || *risk_count>4096) return std::nullopt;
  std::map<std::filesystem::path,Cut> correction_files;
  for (std::size_t i=0;i<*risk_count;++i) {
    const auto correction=r.file(),recovery=r.file();
    if (!correction || !recovery ||
        !correction_files.emplace(correction->path,correction->cut).second ||
        !correction_files.emplace(recovery->path,recovery->cut).second ||
        !prefix_matches(*correction,false) ||
        !prefix_matches(*recovery,false)) return std::nullopt;
  }
  const auto position_count=r.integer(2);
  if (!position_count || *position_count!=*risk_count) return std::nullopt;
  std::set<decltype(key(value.sources.front().stream))> streams;
  for (std::size_t i=0;i<*position_count;++i) {
    const auto stream=r.stream();
    const auto correction=r.file(),recovery=r.file();
    if (!stream || !correction || !recovery ||
        !streams.insert(key(*stream)).second ||
        correction_files.find(correction->path)==correction_files.end() ||
        correction_files.find(recovery->path)==correction_files.end() ||
        correction_files.at(correction->path)!=correction->cut ||
        correction_files.at(recovery->path)!=recovery->cut)
      return std::nullopt;
  }
  if (!r.done() || !prefix_matches(value.manifest,true) ||
      !prefix_matches(value.registry,false) ||
      !prefix_matches(value.candidate,true) ||
      !prefix_matches(value.producer,true) ||
      !prefix_matches(value.oms,false) || !prefix_matches(value.risk,false) ||
      !prefix_matches(value.risk_checkpoint,false) ||
      !prefix_matches(value.position_checkpoint,false))
    return std::nullopt;
  return value;
}
struct HistoryEntry {
  execution::IngressStreamV1 stream;
  std::filesystem::path path;
  std::uint64_t device{},inode{},terminal{},last_sequence{};
  bool retired{};
};
struct HistoryEvidence {
  std::uint64_t generation{};
  BoundFile predecessor,transition,registry,oms,risk;
  std::vector<HistoryEntry> entries;
};
std::optional<HistoryEvidence> parse_history(const Frame& frame) {
  Reader r{frame.bytes,10,frame.bytes.size()-8};
  HistoryEvidence value;
  const auto generation=r.integer(8);
  const auto predecessor=r.file(),transition=r.file(),registry=r.file(),
      oms=r.file(),risk=r.file();
  const auto count=r.integer(2);
  if (!generation || !*generation || !predecessor || !transition ||
      !registry || !oms || !risk || !count || *count<2 || *count>256)
    return std::nullopt;
  value.generation=*generation;
  value.predecessor=*predecessor;value.transition=*transition;
  value.registry=*registry;value.oms=*oms;value.risk=*risk;
  bool retired_found=false;
  for (std::size_t i=0;i<*count;++i) {
    const auto stream=r.stream();
    const auto path=r.path();
    const auto device=r.integer(8),inode=r.integer(8),status=r.integer(1),
        terminal=r.integer(8),last=r.integer(8);
    if (!stream || !path || !device || !inode || !status || !terminal ||
        !last || !*device || !*inode || (*status!=1 && *status!=2) ||
        (*status==1 && *terminal) ||
        (i && !(key(value.entries.back().stream)<key(*stream))))
      return std::nullopt;
    const bool retired=*status==2;
    if (retired) {
      if (retired_found || *last!=*terminal) return std::nullopt;
      retired_found=true;
    }
    value.entries.push_back({*stream,*path,*device,*inode,*terminal,*last,
                             retired});
  }
  if (!r.done() || !retired_found ||
      !prefix_matches(value.predecessor,true) ||
      !prefix_matches(value.registry,false) ||
      !prefix_matches(value.oms,false) || !prefix_matches(value.risk,false))
    return std::nullopt;
  return value;
}
struct CurrentEvidence { BoundFile history,manifest; };
std::optional<CurrentEvidence> parse_current(const Frame& frame) {
  Reader r{frame.bytes,10,frame.bytes.size()-8};
  const auto history=r.file(),manifest=r.file();
  if (!history || !manifest || !r.done() ||
      !prefix_matches(*manifest,true)) return std::nullopt;
  return CurrentEvidence{*history,*manifest};
}
} // namespace

std::optional<RetiredRoleFrameV1>
RetiredLineageProofV1::inspect_immutable(
    const std::array<BoundLineageFileV1,3>& lineage,
    const std::vector<ActiveSourcePrefixCutV1>& covered) {
  if (covered.empty() || covered.size()>256) return std::nullopt;
  const auto transition_frame=read_frame(
      lineage[0].path,{'G','T','R','T'},1);
  const auto history_frame=read_frame(
      lineage[1].path,{'G','T','M','4'},4,lineage[1].cut);
  const auto current_frame=read_frame(
      lineage[2].path,{'G','T','M','5'},5,lineage[2].cut);
  if (!transition_frame || !history_frame || !current_frame)
    return std::nullopt;
  const auto transition=parse_transition(*transition_frame);
  const auto history=parse_history(*history_frame);
  const auto current=parse_current(*current_frame);
  if (!transition || !history || !current ||
      transition->generation==UINT64_MAX ||
      history->generation!=transition->generation+1 ||
      history->transition.path!=lineage[0].path ||
      current->history.path!=lineage[1].path ||
      current->history.cut!=lineage[1].cut ||
      history->predecessor.path!=transition->manifest.path ||
      history->predecessor.cut!=transition->manifest.cut ||
      history->registry.path!=transition->registry.path ||
      history->registry.cut!=transition->registry.cut ||
      history->oms.path!=transition->oms.path ||
      history->oms.cut!=transition->oms.cut ||
      history->risk.path!=transition->risk.path ||
      history->risk.cut!=transition->risk.cut ||
      transition->sources.size()!=history->entries.size() ||
      transition->sources.size()>covered.size()) return std::nullopt;
  const auto transition_crc=static_cast<std::uint64_t>(
      (static_cast<std::uint32_t>(transition_frame->bytes[
          transition_frame->bytes.size()-8])<<24U)|
      (static_cast<std::uint32_t>(transition_frame->bytes[
          transition_frame->bytes.size()-7])<<16U)|
      (static_cast<std::uint32_t>(transition_frame->bytes[
          transition_frame->bytes.size()-6])<<8U)|
      transition_frame->bytes[transition_frame->bytes.size()-5]);
  const Cut transition_bound{transition_frame->cut[0],
      transition_frame->cut[1],transition_frame->cut[2],transition_crc};
  if (transition_bound!=lineage[0].cut ||
      history->transition.cut!=transition_bound) return std::nullopt;
  const auto predecessor=DurableSourceManifestV1::recover(
      transition->manifest.path);
  if (!predecessor ||
      predecessor->generation()!=transition->generation)
    return std::nullopt;
  const auto candidate=read_frame(
      transition->candidate.path,{'G','T','T','1'},1,
      transition->candidate.cut);
  const auto producer=read_frame(
      transition->producer.path,{'G','T','P','1'},1,
      transition->producer.cut);
  if (!candidate || !producer || candidate->bytes.size()!=74 ||
      producer->bytes.size()!=90) return std::nullopt;
  Reader candidate_reader{candidate->bytes,10,candidate->bytes.size()-8};
  Reader producer_reader{producer->bytes,10,producer->bytes.size()-8};
  const auto terminal_stream=candidate_reader.stream();
  const auto terminal_device=candidate_reader.integer(8);
  const auto terminal_inode=candidate_reader.integer(8);
  const auto terminal_sequence=candidate_reader.integer(8);
  const auto closed_stream=producer_reader.stream();
  const auto closed_device=producer_reader.integer(8);
  const auto closed_inode=producer_reader.integer(8);
  const auto closed_sequence=producer_reader.integer(8);
  const auto candidate_device=producer_reader.integer(8);
  const auto candidate_inode=producer_reader.integer(8);
  if (!terminal_stream || !terminal_device || !terminal_inode ||
      !terminal_sequence || !closed_stream || !closed_device ||
      !closed_inode || !closed_sequence || !candidate_device ||
      !candidate_inode || !candidate_reader.done() ||
      !producer_reader.done() ||
      key(*terminal_stream)!=key(*closed_stream) ||
      *terminal_device!=*closed_device ||
      *terminal_inode!=*closed_inode ||
      *terminal_sequence!=*closed_sequence ||
      *candidate_device!=candidate->cut[0] ||
      *candidate_inode!=candidate->cut[1]) return std::nullopt;
  std::vector<SourceEvidence> sorted=transition->sources;
  std::sort(sorted.begin(),sorted.end(),[](const auto& a,const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  std::optional<std::size_t> retired_index;
  for (std::size_t i=0;i<transition->sources.size();++i) {
    const auto& source=transition->sources[i];
    const auto& archived=covered[i];
    const auto& saved=history->entries[i];
    if (key(source.stream)!=key(archived.stream) ||
        source.wal.path!=archived.path ||
        source.wal.cut[0]!=archived.device ||
        source.wal.cut[1]!=archived.inode ||
        source.sequence>archived.classified_sequence ||
        source.wal.cut[2]>archived.byte_size ||
        key(saved.stream)!=key(sorted[i].stream) ||
        saved.path!=sorted[i].wal.path ||
        saved.device!=sorted[i].wal.cut[0] ||
        saved.inode!=sorted[i].wal.cut[1] ||
        saved.last_sequence!=sorted[i].sequence)
      return std::nullopt;
    if (saved.retired) {
      if (retired_index || key(saved.stream)!=key(*terminal_stream) ||
          saved.device!=*terminal_device ||
          saved.inode!=*terminal_inode ||
          saved.terminal!=*terminal_sequence)
        return std::nullopt;
      for (std::size_t j=0;j<transition->sources.size();++j)
        if (key(transition->sources[j].stream)==key(saved.stream)) {
          retired_index=j;
          break;
        }
      if (!retired_index ||
          covered[*retired_index].classified_sequence!=*terminal_sequence ||
          covered[*retired_index].byte_size!=
              transition->sources[*retired_index].wal.cut[2])
        return std::nullopt;
    }
  }
  if (!retired_index ||
      !read_frame(lineage[0].path,{'G','T','R','T'},1,
                  transition_frame->cut) ||
      !read_frame(lineage[1].path,{'G','T','M','4'},4,
                  lineage[1].cut) ||
      !read_frame(lineage[2].path,{'G','T','M','5'},5,
                  lineage[2].cut) ||
      !read_frame(transition->candidate.path,{'G','T','T','1'},1,
                  transition->candidate.cut) ||
      !read_frame(transition->producer.path,{'G','T','P','1'},1,
                  transition->producer.cut)) return std::nullopt;
  const auto& retired=transition->sources[*retired_index];
  return RetiredRoleFrameV1{*terminal_stream,*terminal_sequence,
      *retired_index,retired.wal.path,retired.wal.cut[0],retired.wal.cut[1]};
}

std::optional<RetiredLineageProofV1> RetiredLineageProofV1::recover(
    const std::filesystem::path& transition_path,
    const std::filesystem::path& history_path,
    const std::filesystem::path& current_path,
    const HistoricalFactArchiveV1& archive,
    const DurableIngressSourceRegistry& registry,
    const DurableSourceManifestV1& current_manifest,
    std::optional<Cut> expected_current_cut,
    std::function<void()> before_final_check,
    RetiredWalAccessV1 retired_wal_access) {
  const auto current_registry=registry.capture_cut();
  const auto saved_archive=HistoricalFactArchiveV1::recover(
      archive.path(),archive.bound_cut());
  const auto archived_manifest=DurableSourceManifestV1::recover(
      archive.manifest_path());
  if (!current_registry || !saved_archive || !archived_manifest ||
      (retired_wal_access==RetiredWalAccessV1::MetadataOnly &&
       !HistoricalFactArchiveV1::supports_retired_metadata(
           archive.format_version())) ||
      !registry.verify_cut(*current_registry,SourceCutMatchMode::Exact) ||
      !registry.verify_cut(archive.registry_cut(),
                           SourceCutMatchMode::Prefix) ||
      archive.registry_path()!=registry.path() ||
      archive.manifest_file()!=archived_manifest->file_identity() ||
      archive.manifest_generation()!=archived_manifest->generation() ||
      (archive.manifest_path()!=current_manifest.path() &&
       !current_manifest.contains_ancestor(*archived_manifest)) ||
      !current_manifest.matches(registry) ||
      archive.sources().size()>current_registry->sources.size())
    return std::nullopt;
  const auto transition_frame=read_frame(
      transition_path,{'G','T','R','T'},1);
  const auto history_frame=read_frame(history_path,{'G','T','M','4'},4);
  const auto current_frame=read_frame(current_path,{'G','T','M','5'},5,
                                      expected_current_cut);
  if (!transition_frame || !history_frame || !current_frame)
    return std::nullopt;
  const auto transition=parse_transition(*transition_frame);
  const auto history=parse_history(*history_frame);
  const auto current=parse_current(*current_frame);
  if (!transition || !history || !current ||
      history->generation!=transition->generation+1 ||
      history->transition.path!=transition_path ||
      current->history.path!=history_path ||
      current->history.cut!=history_frame->cut ||
      current->manifest.path!=archived_manifest->path() ||
      current->manifest.cut[0]!=archived_manifest->file_identity().first ||
      current->manifest.cut[1]!=archived_manifest->file_identity().second ||
      transition->registry.path!=registry.path() ||
      history->registry.path!=registry.path() ||
      history->registry.cut!=transition->registry.cut ||
      history->predecessor.path!=transition->manifest.path ||
      history->predecessor.cut!=transition->manifest.cut ||
      history->oms.path!=transition->oms.path ||
      history->oms.cut!=transition->oms.cut ||
      history->risk.path!=transition->risk.path ||
      history->risk.cut!=transition->risk.cut ||
      transition->sources.size()!=history->entries.size() ||
      transition->sources.size()>archive.sources().size())
    return std::nullopt;
  const auto transition_crc=static_cast<std::uint64_t>(
      (static_cast<std::uint32_t>(transition_frame->bytes[
          transition_frame->bytes.size()-8])<<24U)|
      (static_cast<std::uint32_t>(transition_frame->bytes[
          transition_frame->bytes.size()-7])<<16U)|
      (static_cast<std::uint32_t>(transition_frame->bytes[
          transition_frame->bytes.size()-6])<<8U)|
      transition_frame->bytes[transition_frame->bytes.size()-5]);
  const Cut transition_bound{transition_frame->cut[0],
      transition_frame->cut[1],transition_frame->cut[2],transition_crc};
  if (history->transition.cut!=transition_bound) return std::nullopt;
  const auto predecessor=DurableSourceManifestV1::recover(
      transition->manifest.path);
  if (!predecessor ||
      predecessor->generation()!=transition->generation ||
      !current_manifest.contains_ancestor(*predecessor))
    return std::nullopt;
  const auto candidate=read_frame(
      transition->candidate.path,{'G','T','T','1'},1,
      transition->candidate.cut);
  const auto producer=read_frame(
      transition->producer.path,{'G','T','P','1'},1,
      transition->producer.cut);
  if (!candidate || !producer || candidate->bytes.size()!=74 ||
      producer->bytes.size()!=90) return std::nullopt;
  Reader candidate_reader{candidate->bytes,10,candidate->bytes.size()-8};
  Reader producer_reader{producer->bytes,10,producer->bytes.size()-8};
  const auto terminal_stream=candidate_reader.stream();
  const auto terminal_device=candidate_reader.integer(8);
  const auto terminal_inode=candidate_reader.integer(8);
  const auto terminal_sequence=candidate_reader.integer(8);
  const auto closed_stream=producer_reader.stream();
  const auto closed_device=producer_reader.integer(8);
  const auto closed_inode=producer_reader.integer(8);
  const auto closed_sequence=producer_reader.integer(8);
  const auto candidate_device=producer_reader.integer(8);
  const auto candidate_inode=producer_reader.integer(8);
  if (!terminal_stream || !terminal_device || !terminal_inode ||
      !terminal_sequence || !closed_stream || !closed_device ||
      !closed_inode || !closed_sequence || !candidate_device ||
      !candidate_inode || !candidate_reader.done() ||
      !producer_reader.done() ||
      key(*terminal_stream)!=key(*closed_stream) ||
      *terminal_device!=*closed_device ||
      *terminal_inode!=*closed_inode ||
      *terminal_sequence!=*closed_sequence ||
      *candidate_device!=candidate->cut[0] ||
      *candidate_inode!=candidate->cut[1]) return std::nullopt;
  std::vector<SourceEvidence> sorted=transition->sources;
  std::sort(sorted.begin(),sorted.end(),[](const auto& a,const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  std::optional<std::size_t> retired_index;
  for (std::size_t i=0;i<transition->sources.size();++i) {
    const auto& old=transition->sources[i];
    const auto& registered=current_registry->sources[i];
    const auto& covered=archive.sources()[i].prefix;
    const auto& saved=history->entries[i];
    if (key(old.stream)!=key(registered.stream) ||
        old.wal.path!=registered.path ||
        old.wal.cut[0]!=registered.device ||
        old.wal.cut[1]!=registered.inode ||
        key(covered.stream)!=key(old.stream) ||
        covered.path!=old.wal.path ||
        covered.device!=old.wal.cut[0] ||
        covered.inode!=old.wal.cut[1] ||
        covered.classified_sequence<old.sequence ||
        covered.byte_size<old.wal.cut[2] ||
        !(saved.retired && retired_wal_access==
              RetiredWalAccessV1::MetadataOnly ?
          metadata_matches(old.wal,false,
              archive.sources()[i].wal_times) :
          prefix_matches(old.wal,false))) return std::nullopt;
    if (key(saved.stream)!=key(sorted[i].stream) ||
        saved.path!=sorted[i].wal.path ||
        saved.device!=sorted[i].wal.cut[0] ||
        saved.inode!=sorted[i].wal.cut[1] ||
        saved.last_sequence!=sorted[i].sequence)
      return std::nullopt;
    if (saved.retired) {
      if (retired_index || key(saved.stream)!=key(*terminal_stream) ||
          saved.device!=*terminal_device ||
          saved.inode!=*terminal_inode ||
          saved.terminal!=*terminal_sequence)
        return std::nullopt;
      for (std::size_t j=0;j<transition->sources.size();++j)
        if (key(transition->sources[j].stream)==key(saved.stream)) {
          retired_index=j;
          break;
        }
      if (!retired_index ||
          archive.sources()[*retired_index].prefix.classified_sequence!=
              *terminal_sequence ||
          archive.sources()[*retired_index].prefix.byte_size!=
              transition->sources[*retired_index].wal.cut[2])
        return std::nullopt;
    }
  }
  if (!retired_index) return std::nullopt;
  if (!(retired_wal_access==RetiredWalAccessV1::MetadataOnly ?
        metadata_matches(transition->sources[*retired_index].wal,true,
                         archive.sources()[*retired_index].wal_times) :
        prefix_matches(transition->sources[*retired_index].wal,true)))
    return std::nullopt;
  for (std::size_t i=0;i<archive.sources().size();++i) {
    const auto& covered=archive.sources()[i].prefix;
    const auto& registered=current_registry->sources[i];
    if (key(covered.stream)!=key(registered.stream) ||
        covered.path!=registered.path ||
        covered.device!=registered.device ||
        covered.inode!=registered.inode ||
        !(i==*retired_index && retired_wal_access==
              RetiredWalAccessV1::MetadataOnly ?
          metadata_matches({covered.path,{covered.device,covered.inode,
                            covered.byte_size,covered.crc32}},false,
                            archive.sources()[i].wal_times) :
          prefix_matches({covered.path,{covered.device,covered.inode,
                          covered.byte_size,covered.crc32}},false)))
      return std::nullopt;
  }
  if (before_final_check) before_final_check();
  if (!registry.verify_cut(*current_registry,SourceCutMatchMode::Exact) ||
      !current_manifest.matches(registry) ||
      !HistoricalFactArchiveV1::recover(archive.path(),
                                        archive.bound_cut()) ||
      !read_frame(transition_path,{'G','T','R','T'},1,
                  transition_frame->cut) ||
      !read_frame(history_path,{'G','T','M','4'},4,
                  history_frame->cut) ||
      !read_frame(current_path,{'G','T','M','5'},5,
                  current_frame->cut) ||
      !read_frame(transition->candidate.path,{'G','T','T','1'},1,
                  transition->candidate.cut) ||
      !read_frame(transition->producer.path,{'G','T','P','1'},1,
                  transition->producer.cut) ||
      !parse_transition(*transition_frame) ||
      !parse_history(*history_frame) ||
      !parse_current(*current_frame) ||
      !(retired_wal_access==RetiredWalAccessV1::MetadataOnly ?
        metadata_matches(transition->sources[*retired_index].wal,true,
                         archive.sources()[*retired_index].wal_times) :
        prefix_matches(transition->sources[*retired_index].wal,true)))
    return std::nullopt;
  for (std::size_t i=0;i<archive.sources().size();++i) {
    const auto& covered=archive.sources()[i].prefix;
    if (!(i==*retired_index && retired_wal_access==
              RetiredWalAccessV1::MetadataOnly ?
          metadata_matches({covered.path,{covered.device,covered.inode,
                            covered.byte_size,covered.crc32}},false,
                            archive.sources()[i].wal_times) :
          prefix_matches({covered.path,{covered.device,covered.inode,
                          covered.byte_size,covered.crc32}},false)))
      return std::nullopt;
  }
  if (!registry.verify_cut(*current_registry,SourceCutMatchMode::Exact) ||
      !current_manifest.matches(registry)) return std::nullopt;
  RetiredLineageProofV1 proof;
  proof.retired_=*terminal_stream;
  proof.terminal_sequence_=*terminal_sequence;
  proof.archive_source_index_=*retired_index;
  proof.transition_cut_=transition_bound;
  proof.history_cut_=history_frame->cut;
  proof.current_cut_=current_frame->cut;
  proof.transition_path_=transition_path;
  proof.history_path_=history_path;
  proof.current_path_=current_path;
  proof.archive_path_=archive.path();
  proof.archive_cut_=archive.bound_cut();
  for (const auto& source:archive.sources())
    proof.covered_.push_back(source.prefix);
  return proof;
}

} // namespace gtrader::execution_flow
